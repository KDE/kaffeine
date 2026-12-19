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
#include <QLocale>
#include <QPainter>
#include <QRegularExpression>

#include <algorithm>
#include <vector>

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
		std::lock_guard<std::mutex> lock(m_subtitleMutex);
		m_subtitleNames.clear();
		m_subtitleStreamIndexes.clear();
		m_subtitleCues.clear();
	}
	m_selectedSubtitle.store(-1, std::memory_order_relaxed);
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

	std::vector<std::pair<int, AVCodecContext *>> subtitleDecoders;
	QStringList subtitleNames;
	QVector<int> subtitleStreamIndexes;
	for (unsigned int i = 0; i < format->nb_streams; ++i) {
		AVStream *stream = format->streams[i];
		if (stream->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
			continue;

		const AVCodec *decoder = avcodec_find_decoder(stream->codecpar->codec_id);
		if (!decoder)
			continue;
		AVCodecContext *context = avcodec_alloc_context3(decoder);
		if (!context ||
		    avcodec_parameters_to_context(context, stream->codecpar) < 0 ||
		    avcodec_open2(context, decoder, nullptr) < 0) {
			avcodec_free_context(&context);
			continue;
		}

		AVDictionaryEntry *title = av_dict_get(
			stream->metadata, "title", nullptr, 0);
		AVDictionaryEntry *language = av_dict_get(
			stream->metadata, "language", nullptr, 0);
		QString name = title ? QString::fromUtf8(title->value) : QString();
		if (name.isEmpty() &&
		    stream->codecpar->codec_id == AV_CODEC_ID_DVB_TELETEXT) {
			name = QStringLiteral("Teletext");
			if (language) {
				const QLocale::Language languageCode = QLocale::codeToLanguage(
					QString::fromLatin1(language->value), QLocale::ISO639);
				if (languageCode != QLocale::C &&
				    languageCode != QLocale::AnyLanguage) {
					name = QStringLiteral("Teletext - (%1)").arg(
						QLocale::languageToString(languageCode));
				}
			}
		} else if (name.isEmpty() && language) {
			name = QString::fromUtf8(language->value);
		}
		if (name.isEmpty())
			name = QStringLiteral("Subtitle %1").arg(subtitleNames.size() + 1);

		subtitleNames.append(name);
		subtitleStreamIndexes.append(static_cast<int>(i));
		subtitleDecoders.emplace_back(static_cast<int>(i), context);
	}
	{
		std::lock_guard<std::mutex> lock(m_subtitleMutex);
		m_subtitleNames = subtitleNames;
		m_subtitleStreamIndexes = subtitleStreamIndexes;
		m_subtitleCues.clear();
	}
	m_selectedSubtitle.store(-1, std::memory_order_relaxed);
	emit subtitlesChanged(m_generation);
	auto freeSubtitleDecoders = [&] {
		for (auto &decoder : subtitleDecoders)
			avcodec_free_context(&decoder.second);
	};

	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	if (!packet || !frame) {
		av_packet_free(&packet);
		av_frame_free(&frame);
		avcodec_free_context(&codecContext);
		freeSubtitleDecoders();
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

		/*
		 * Apply the stream's color matrix and range.
		 * Swscale defaults assume BT.601 limited range.
		 * DVB HD services are usually BT.709.
		 */
		{
			const int swsSpace =
			    swsColorspaceId(static_cast<int>(decodedFrame->colorspace));
			const int *coefficients = sws_getCoefficients(swsSpace);
			if (coefficients)
			    sws_setColorspaceDetails(
				swscaleContext, coefficients,
				swsSrcRange(static_cast<int>(decodedFrame->color_range)),
				coefficients, 1,
				/* brightness, contrast, saturation in 16.16 fixed point */
				0, 1 << 16, 1 << 16);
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
				for (auto &decoder : subtitleDecoders)
					avcodec_flush_buffers(decoder.second);
				{
					std::lock_guard<std::mutex> lock(m_subtitleMutex);
					m_subtitleCues.clear();
				}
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

		const int subtitleTrack = [&] {
			for (size_t i = 0; i < subtitleDecoders.size(); ++i) {
				if (subtitleDecoders[i].first == packet->stream_index)
					return static_cast<int>(i);
			}
			return -1;
		}();
		if (subtitleTrack >= 0) {
			AVSubtitle subtitle{};
			int gotSubtitle = 0;
			AVCodecContext *context = subtitleDecoders[subtitleTrack].second;
			if (avcodec_decode_subtitle2(context, &subtitle, &gotSubtitle,
						     packet) >= 0 && gotSubtitle) {
				AVStream *stream = format->streams[packet->stream_index];
				qint64 packetPtsUs = AV_NOPTS_VALUE;
				if (packet->pts != AV_NOPTS_VALUE)
					packetPtsUs = av_rescale_q(packet->pts, stream->time_base,
								      AV_TIME_BASE_Q);
				else if (subtitle.pts != AV_NOPTS_VALUE)
					packetPtsUs = subtitle.pts;
				QVector<SubtitleCue> cues;
				if (packetPtsUs != AV_NOPTS_VALUE) {
					const qint64 startUs = packetPtsUs +
						static_cast<qint64>(subtitle.start_display_time) * 1000;
					qint64 endUs = packetPtsUs +
						static_cast<qint64>(subtitle.end_display_time) * 1000;
					if (endUs <= startUs)
						endUs = startUs + 5000000;
					for (unsigned int i = 0; i < subtitle.num_rects; ++i) {
						const AVSubtitleRect *rect = subtitle.rects[i];
						if (rect->type == SUBTITLE_BITMAP) {
							QImage image = renderBitmapSubtitle(*rect);
							if (image.isNull())
								continue;
							cues.append({std::move(image), QRect(rect->x, rect->y,
												  rect->w, rect->h),
									     startUs, endUs, subtitleTrack});
						} else {
							QString text = rect->text ? QString::fromUtf8(rect->text) : QString();
							if (text.isEmpty() && rect->ass) {
								text = QString::fromUtf8(rect->ass);
								int textStart = -1;
								int fieldSeparators = 0;
								for (int i = 0; i < text.size(); ++i) {
									if (text.at(i) == QLatin1Char(',') &&
										    ++fieldSeparators == 8) {
										textStart = i + 1;
										break;
									}
								}
								if (textStart >= 0)
									text = text.mid(textStart);
								text.remove(QRegularExpression(QStringLiteral("\\\\{[^}]*\\\\}")));
								text.replace(QStringLiteral("\\\\N"), QStringLiteral("\\n"));
								text.replace(QStringLiteral("\\\\n"), QStringLiteral("\\n"));
								text.replace(QStringLiteral("\\\\h"), QStringLiteral(" "));
							}
							if (text.isEmpty())
								continue;
							const int canvasWidth = std::max(
								1, m_videoWidth.load(std::memory_order_relaxed));
							const int canvasHeight = std::max(
								1, m_videoHeight.load(std::memory_order_relaxed));
							const int width = std::clamp(canvasWidth, 320, 3840);
							const int height = std::clamp(canvasHeight, 180, 2160);
							QImage image(width, height, QImage::Format_ARGB32_Premultiplied);
							image.fill(Qt::transparent);
							QPainter painter(&image);
							painter.setRenderHint(QPainter::TextAntialiasing);
							QFont font = painter.font();
							font.setPixelSize(std::max(18, height / 24));
							font.setBold(true);
							painter.setFont(font);
							const QRect textRect(30, height * 3 / 4, width - 60, height / 4 - 20);
							painter.setPen(QPen(Qt::black, 4));
							painter.drawText(textRect.translated(1, 1), Qt::AlignHCenter |
									Qt::AlignBottom | Qt::TextWordWrap, text);
							painter.setPen(Qt::white);
							painter.drawText(textRect, Qt::AlignHCenter | Qt::AlignBottom |
									Qt::TextWordWrap, text);
							cues.append({std::move(image),
								     QRect(0, 0, canvasWidth, canvasHeight),
								     startUs, endUs, subtitleTrack});
						}
					}
					if (!cues.isEmpty()) {
						std::lock_guard<std::mutex> lock(m_subtitleMutex);
						m_subtitleCues.erase(std::remove_if(m_subtitleCues.begin(),
										  m_subtitleCues.end(),
							[packetPtsUs](const SubtitleCue &cue) {
							return cue.endUs <= packetPtsUs - 10000000;
						}), m_subtitleCues.end());
						m_subtitleCues += cues;
						auto cueBytes = [this] {
							qint64 bytes = 0;
							for (const SubtitleCue &cue : m_subtitleCues)
								bytes += cue.image.sizeInBytes();
							return bytes;
						};
						while (!m_subtitleCues.isEmpty() &&
						       (m_subtitleCues.size() > 128 ||
							cueBytes() > 32 * 1024 * 1024))
							m_subtitleCues.removeFirst();
					}
				}
			}
			avsubtitle_free(&subtitle);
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
	freeSubtitleDecoders();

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

QStringList FfmpegPlayback::subtitleNames() const
{
	std::lock_guard<std::mutex> lock(m_subtitleMutex);
	return m_subtitleNames;
}

QImage FfmpegPlayback::renderBitmapSubtitle(const AVSubtitleRect &rect)
{
	if (rect.type != SUBTITLE_BITMAP || !rect.data[0] || !rect.data[1] ||
	    rect.w <= 0 || rect.h <= 0 || rect.linesize[0] < rect.w ||
	    rect.nb_colors <= 0)
		return QImage();

	const auto *palette = reinterpret_cast<const QRgb *>(rect.data[1]);
	const int paletteSize = std::min(rect.nb_colors, 256);
	QImage image(rect.w, rect.h, QImage::Format_ARGB32);
	for (int y = 0; y < rect.h; ++y) {
		const uint8_t *row = rect.data[0] + y * rect.linesize[0];
		QRgb *dest = reinterpret_cast<QRgb *>(image.scanLine(y));
		for (int x = 0; x < rect.w; ++x)
			dest[x] = row[x] < paletteSize ? palette[row[x]] : qRgba(0, 0, 0, 0);
	}
	return image;
}

bool FfmpegPlayback::isSubtitleCueVisible(qint64 ptsUs, qint64 startUs,
					     qint64 endUs)
{
	return ptsUs != AV_NOPTS_VALUE && startUs <= ptsUs && ptsUs < endUs;
}

int FfmpegPlayback::swsColorspaceId(int colorspace)
{
	switch (colorspace) {
	case AVCOL_SPC_BT709:
		return SWS_CS_ITU709;

	case AVCOL_SPC_FCC:
		return SWS_CS_FCC;

	case AVCOL_SPC_BT470BG:
		return SWS_CS_ITU601;

	case AVCOL_SPC_SMPTE170M:
		return SWS_CS_SMPTE170M;

	case AVCOL_SPC_SMPTE240M:
		return SWS_CS_SMPTE240M;

	case AVCOL_SPC_BT2020_NCL:
		return SWS_CS_BT2020;

	/* Unespecified and everything else: map as default */
	default:
		return SWS_CS_DEFAULT;
	}
}

int FfmpegPlayback::swsSrcRange(int colorRange)
{
	/*
	 * swscale's srcRange flag: 1 = full range (JPEG), 0 = limited
	 * (MPEG).  Unspecified is treated as limited, matching the
	 * broadcast convention.
	 */
	return colorRange == AVCOL_RANGE_JPEG ? 1 : 0;
}

QVector<FfmpegPlayback::SubtitleCue>
FfmpegPlayback::subtitlesAt(qint64 ptsUs) const
{
	const int selected = m_selectedSubtitle.load(std::memory_order_relaxed);
	QVector<SubtitleCue> active;
	if (selected < 0 || ptsUs == AV_NOPTS_VALUE)
		return active;

	std::lock_guard<std::mutex> lock(m_subtitleMutex);
	for (const SubtitleCue &cue : m_subtitleCues) {
		if (cue.trackIndex == selected &&
		    isSubtitleCueVisible(ptsUs, cue.startUs, cue.endUs))
			active.append(cue);
	}
	return active;
}

void FfmpegPlayback::setCurrentSubtitle(int index)
{
	m_selectedSubtitle.store(index, std::memory_order_relaxed);
}
