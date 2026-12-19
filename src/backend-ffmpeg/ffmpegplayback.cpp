/*
 * ffmpegplayback.cpp
 *
 * Copyright (C) 2026 Mauro Carvalho Chehab <mchehab+huawei@kernel.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "ffmpegplayback.h"

#include <QDebug>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

FfmpegPlayback::FfmpegPlayback(QObject *parent) : QObject(parent)
{
}

FfmpegPlayback::~FfmpegPlayback()
{
	stop();
}

void FfmpegPlayback::start(const QString &path, quint64 generation,
			       int openDeadlineMs)
{
	m_path = path;
	m_generation = generation;
	m_openDeadlineMs = openDeadlineMs;
	m_cancelRequested.store(false, std::memory_order_release);
	m_videoWidth.store(0, std::memory_order_relaxed);
	m_videoHeight.store(0, std::memory_order_relaxed);
	m_currentTimeMs.store(0, std::memory_order_relaxed);
	m_totalTimeMs.store(0, std::memory_order_relaxed);
	m_seekRequestMs.store(-1, std::memory_order_relaxed);
	m_seekable.store(false, std::memory_order_relaxed);
	{
		std::lock_guard<std::mutex> lock(m_chapterMutex);
		m_chapterStartsMs.clear();
	}
	{
		std::lock_guard<std::mutex> lock(m_frameMutex);
		m_frames.clear();
		m_notificationPending = false;
	}

	/*
	 * The members above are written before the thread starts; the
	 * std::thread constructor establishes the happens-before edge.
	 */
	m_thread = std::thread([this] { run(); });
}

void FfmpegPlayback::stop()
{
	m_cancelRequested.store(true, std::memory_order_release);
	m_input.cancel();
	if (m_thread.joinable())
		m_thread.join();
}

bool FfmpegPlayback::takeLatestFrame(QImage &frame)
{
	std::lock_guard<std::mutex> lock(m_frameMutex);
	if (m_frames.empty())
		return false;

	/*
	 * Live presentation keeps the newest picture: hand over the last
	 * queued frame and drop the older ones.
	 */
	frame = std::move(m_frames.back());
	m_frames.clear();
	m_notificationPending = false;
	return true;
}

QSize FfmpegPlayback::videoSize() const
{
	return QSize(m_videoWidth.load(std::memory_order_relaxed),
		    m_videoHeight.load(std::memory_order_relaxed));
}

void FfmpegPlayback::pushFrame(QImage &&frame)
{
	bool notify = false;
	{
		std::lock_guard<std::mutex> lock(m_frameMutex);
		if (m_frames.size() >= kMaxQueuedFrames) {
			/*
			 * The GUI cannot keep up: drop the oldest frames
			 * first so the queue stays bounded.
			 */
			m_frames.pop_front();
		}
		m_frames.push_back(std::move(frame));

		/*
		 * Coalesce the notifications: while one queued event is
		 * already in flight the worker stays quiet, and the GUI
		 * slot drains everything that is queued anyway.
		 */
		if (!m_notificationPending) {
			m_notificationPending = true;
			notify = true;
		}
	}

	if (notify)
		emit frameAvailable(m_generation);
}

void FfmpegPlayback::run()
{
	m_wallStart = std::chrono::steady_clock::now();

	const FfmpegInput::Status status =
	    m_input.open(m_path.toStdString(), kAnalyzeBytes, m_openDeadlineMs);
	if (m_cancelRequested.load(std::memory_order_acquire)) {
		emit sessionFinished(m_generation, Cancelled);
		return;
	}
	if (status != FfmpegInput::Status::Ok) {
		qWarning() << "FFmpeg backend: cannot open" << m_path
			   << "status" << static_cast<int>(status);
		emit sessionFinished(m_generation, Error);
		return;
	}

	AVFormatContext *format = m_input.format();
	const bool liveInput = FfmpegInput::isFifo(m_path.toStdString());
	m_seekable.store(!liveInput && format->pb &&
			 (format->pb->seekable & AVIO_SEEKABLE_NORMAL),
			 std::memory_order_relaxed);
	{
		QVector<qint64> starts;
		starts.reserve(static_cast<int>(format->nb_chapters));
		for (unsigned int i = 0; i < format->nb_chapters; ++i) {
			const AVChapter *chapter = format->chapters[i];
			starts.append(av_rescale_q(chapter->start, chapter->time_base,
						   AVRational{1, 1000}));
		}
		std::lock_guard<std::mutex> lock(m_chapterMutex);
		m_chapterStartsMs = starts;
	}
	emit chaptersChanged(m_generation);

	/*
	 * The demuxer may open an input without streams: a recording that
	 * starts mid-stream, for example, only reveals its services after
	 * the extra analysis avformat_find_stream_info() performs.
	 */
	const int infoRet = avformat_find_stream_info(format, nullptr);
	if (format->nb_streams == 0) {
		qWarning() << "FFmpeg backend: no streams in" << m_path
			   << "info ret" << infoRet;
		emit sessionFinished(m_generation, Error);
		return;
	}

	const int videoIndex =
	    av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (videoIndex < 0) {
		qWarning() << "FFmpeg backend: no video stream in" << m_path;
		emit sessionFinished(m_generation, Error);
		return;
	}

	AVStream *videoStream = format->streams[videoIndex];
	const AVCodecParameters *parameters = videoStream->codecpar;
	m_videoWidth.store(parameters->width, std::memory_order_relaxed);
	m_videoHeight.store(parameters->height, std::memory_order_relaxed);
	emit videoSizeChanged(m_generation,
			      QSize(parameters->width, parameters->height));

	const AVCodec *decoder = avcodec_find_decoder(parameters->codec_id);
	if (!decoder) {
		qWarning() << "FFmpeg backend: no decoder for stream" << videoIndex
			   << "codec" << parameters->codec_id;
		emit sessionFinished(m_generation, Error);
		return;
	}

	AVCodecContext *codecContext = avcodec_alloc_context3(decoder);
	if (!codecContext ||
	    avcodec_parameters_to_context(codecContext, parameters) < 0 ||
	    avcodec_open2(codecContext, decoder, nullptr) < 0) {
		qWarning() << "FFmpeg backend: cannot open decoder for stream"
			   << videoIndex;
		avcodec_free_context(&codecContext);
		emit sessionFinished(m_generation, Error);
		return;
	}

	/*
	 * Undecodable video packets are skipped, not fatal: weak signal
	 * or a mid-stream start produce bursts of corrupt packets that
	 * recover at the next keyframe (measured up to 56 consecutive on
	 * live DVB-C captures), so video must never be disabled for a
	 * streak alone.  The counter only rate-limits the warning.
	 */
	int videoSendErrors = 0;

	if (format->duration > 0)
		m_totalTimeMs.store(format->duration / 1000, std::memory_order_relaxed);

	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	if (!packet || !frame) {
		av_packet_free(&packet);
		av_frame_free(&frame);
		avcodec_free_context(&codecContext);
		emit sessionFinished(m_generation, Error);
		return;
	}

	SwsContext *swscaleContext = nullptr;
	int64_t firstPts = AV_NOPTS_VALUE;
	qint64 seekOffsetMs = 0;
	bool endOfStream = false;
	bool failed = false;

	/*
	 * Converts one decoded frame to ARGB32 and queues it.  The
	 * presentation time is relative to the first decoded frame, with
	 * a wall-clock fallback for streams without timestamps.
	 */
	auto convert = [&](AVFrame *decodedFrame) {
		/*
		 * sws_getCachedContext() reuses the context while the frame
		 * geometry/format do not change and reconfigures it when they
		 * do, so a mid-stream format change cannot leak or crash.
		 */
		swscaleContext =
		    sws_getCachedContext(swscaleContext, decodedFrame->width,
					decodedFrame->height,
					static_cast<AVPixelFormat>(decodedFrame->format),
					decodedFrame->width,
					decodedFrame->height,
					AV_PIX_FMT_RGB32, SWS_BILINEAR,
					nullptr, nullptr, nullptr);
		if (!swscaleContext) {
			qWarning() << "FFmpeg backend: cannot create the swscale context";
			failed = true;
			return;
		}

		QImage image(decodedFrame->width, decodedFrame->height,
			     QImage::Format_ARGB32);
		uint8_t *destination[4] = { image.bits(), nullptr, nullptr, nullptr };
		const int lineSize = static_cast<int>(image.bytesPerLine());
		int destinationLinesize[4] = { lineSize, 0, 0, 0 };
		const int outputLines = sws_scale(
			swscaleContext, decodedFrame->data, decodedFrame->linesize,
			0, decodedFrame->height, destination, destinationLinesize);
		if (outputLines != decodedFrame->height) {
			qWarning() << "FFmpeg backend: incomplete video color conversion;"
				   << outputLines << "of" << decodedFrame->height
				   << "lines produced";
			failed = true;
			return;
		}

		const int64_t pts = decodedFrame->best_effort_timestamp;
		if (pts != AV_NOPTS_VALUE) {
			if (firstPts == AV_NOPTS_VALUE)
				firstPts = pts;
			const int64_t microseconds =
			    av_rescale_q(pts - firstPts, videoStream->time_base,
					 AV_TIME_BASE_Q);
			m_currentTimeMs.store(seekOffsetMs + microseconds / 1000,
					      std::memory_order_relaxed);
		} else {
			const auto milliseconds =
			    std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - m_wallStart)
				.count();
			m_currentTimeMs.store(static_cast<qint64>(milliseconds),
					      std::memory_order_relaxed);
		}

		pushFrame(std::move(image));
	};

	while (!m_cancelRequested.load(std::memory_order_acquire) &&
	       !endOfStream && !failed) {
		const qint64 seekMs =
		    m_seekRequestMs.exchange(-1, std::memory_order_acq_rel);
		if (seekMs >= 0) {
			bool seekSucceeded = false;
			if (m_seekable.load(std::memory_order_relaxed)) {
				const int64_t target =
				    av_rescale_q(seekMs, AVRational{1, 1000},
						  AV_TIME_BASE_Q);
				seekSucceeded =
				    avformat_seek_file(format, -1, INT64_MIN, target,
						       INT64_MAX, AVSEEK_FLAG_BACKWARD) >= 0;
			}
			if (seekSucceeded) {
				if (codecContext)
					avcodec_flush_buffers(codecContext);
				av_packet_unref(packet);
				av_frame_unref(frame);
				{
					std::lock_guard<std::mutex> lock(m_frameMutex);
					m_frames.clear();
					m_notificationPending = false;
				}
				m_currentTimeMs.store(seekMs,
						      std::memory_order_relaxed);
				seekOffsetMs = seekMs;
				firstPts = AV_NOPTS_VALUE;
			}
			emit seekCompleted(m_generation, seekMs, seekSucceeded);
		}

		const int ret = m_input.readPacket(packet);
		if (ret == AVERROR_EOF) {
			endOfStream = true;
			break;
		}
		if (ret < 0) {
			if (ret == AVERROR_EXIT ||
			    m_cancelRequested.load(std::memory_order_acquire))
				break;
			qWarning() << "FFmpeg backend: read failure on" << m_path;
			failed = true;
			break;
		}

		if (packet->stream_index == videoIndex) {
			/*
			 * Feed the decoder.  When its input FIFO is full
			 * (EAGAIN) drain it and retry the same packet
			 * instead of dropping it, then deliver everything
			 * the decoder has buffered.  A bad packet must not
			 * end the session: skip it and keep decoding, since
			 * corrupt bursts recover at the next keyframe.
			 */
			for (;;) {
				const int sendRet =
				    avcodec_send_packet(codecContext, packet);
				if (sendRet == 0) {
					videoSendErrors = 0;
					break;
				}
				if (sendRet != AVERROR(EAGAIN)) {
					if (videoSendErrors == 0)
						qWarning() << "FFmpeg backend: undecodable video packet, skipping";
					++videoSendErrors;
					break;
				}
				if (avcodec_receive_frame(codecContext, frame) < 0) {
					/*
					 * Nothing deliverable right now:
					 * drop the packet rather than
					 * stalling the live stream.
					 */
					break;
				}
				if (!m_cancelRequested.load(std::memory_order_acquire))
					convert(frame);
				av_frame_unref(frame);
			}

			while (!failed &&
			       !m_cancelRequested.load(std::memory_order_acquire) &&
			       avcodec_receive_frame(codecContext, frame) == 0) {
				convert(frame);
				av_frame_unref(frame);
			}
		}

		av_packet_unref(packet);
	}

	if (endOfStream && !failed
	    && !m_cancelRequested.load(std::memory_order_acquire)) {
		/* Flush the decoder so the frames it still holds get out. */
		avcodec_send_packet(codecContext, nullptr);
		while (!m_cancelRequested.load(std::memory_order_acquire) &&
		       avcodec_receive_frame(codecContext, frame) == 0) {
			convert(frame);
			av_frame_unref(frame);
		}
	}

	av_frame_free(&frame);
	av_packet_free(&packet);
	sws_freeContext(swscaleContext);
	avcodec_free_context(&codecContext);

	const int finishStatus = m_cancelRequested.load(std::memory_order_acquire)
				     ? Cancelled
				     : (endOfStream && !failed ? EndOfStream : Error);
	emit sessionFinished(m_generation, finishStatus);
}

void FfmpegPlayback::seek(qint64 timeMs)
{
	if (timeMs >= 0)
		m_seekRequestMs.store(timeMs, std::memory_order_release);
}

QVector<qint64> FfmpegPlayback::chapterStartsMs() const
{
	std::lock_guard<std::mutex> lock(m_chapterMutex);
	return m_chapterStartsMs;
}
