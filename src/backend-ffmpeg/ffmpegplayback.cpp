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
#include "ffmpegaccelerator.h"
#include "../configuration.h"

#include <QDebug>
#include <QColor>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QLocale>
#include <QFont>
#include <QFontMetrics>
#include <QPainter>
#include <QRegularExpression>

#include <algorithm>
#include <limits>
#include <memory>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

FfmpegPlayback::FfmpegPlayback(QObject *parent) : QObject(parent)
{
}

FfmpegPlayback::~FfmpegPlayback()
{
	stop();
}

/* A bounded queue of owned AVPackets shared between the demultiplexer
 * thread (producer) and one stream worker thread (consumer). */
bool PacketQueue::push(AVPacket *packet)
{
	return push(packet, false);
}

bool PacketQueue::push(AVPacket *packet, bool dropOldest)
{
	if (!packet)
		return false;
	std::unique_lock<std::mutex> lock(m_mutex);
	if (!dropOldest) {
		m_notFull.wait(lock, [this] {
			return m_stopped || m_packets.size() < m_maxPackets;
		});
	}
	if (m_stopped)
		return false;
	if (m_packets.size() >= m_maxPackets) {
		if (!dropOldest)
			return false;
		av_packet_free(&m_packets.front());
		m_packets.pop_front();
	}
	m_packets.push_back(packet);
	m_notEmpty.notify_one();
	return true;
}

AVPacket *PacketQueue::pop()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	m_notEmpty.wait(lock, [this] {
		return m_stopped || m_producerDone || !m_packets.empty();
	});
	if (m_packets.empty())
		return nullptr;
	AVPacket *packet = m_packets.front();
	m_packets.pop_front();
	m_notFull.notify_one();
	return packet;
}

PacketQueue::PopResult PacketQueue::pop(AVPacket *&packet,
					std::chrono::milliseconds timeout)
{
	std::unique_lock<std::mutex> lock(m_mutex);
	packet = nullptr;
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (m_packets.empty() && !m_stopped && !m_producerDone) {
		if (m_notEmpty.wait_for(
			    lock,
			    deadline - std::chrono::steady_clock::now()) ==
		    std::cv_status::timeout)
			break;
	}
	if (!m_packets.empty()) {
		packet = m_packets.front();
		m_packets.pop_front();
		m_notFull.notify_one();
		return PopResult::Packet;
	}
	if (m_stopped || m_producerDone)
		return PopResult::Finished;
	return PopResult::Timeout;
}

void PacketQueue::close()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_producerDone = true;
	}
	m_notEmpty.notify_all();
	m_notFull.notify_all();
}

void PacketQueue::stop()
{
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stopped = true;
	}
	m_notEmpty.notify_all();
	m_notFull.notify_all();
}

void PacketQueue::reset()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	for (AVPacket *queued : m_packets)
		av_packet_free(&queued);
	m_packets.clear();
	m_producerDone = false;
	m_stopped = false;
	m_notEmpty.notify_all();
	m_notFull.notify_all();
}

bool PacketQueue::empty() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_packets.empty();
}

std::size_t PacketQueue::size() const
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_packets.size();
}

void FfmpegPlayback::start(const QString &path, quint64 generation,
			       int openDeadlineMs, const QString &forcedFormat)
{
	m_path = path;
	m_forcedFormat = forcedFormat;
	m_generation = generation;
	m_openDeadlineMs = openDeadlineMs;
	m_cancelRequested.store(false, std::memory_order_release);
	m_paused.store(false, std::memory_order_release);
	m_audioClockPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
	m_lastDecodedVideoPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
	m_displayedVideoPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
	m_frameQueueDrops.store(0, std::memory_order_relaxed);
	m_videoWidth.store(0, std::memory_order_relaxed);
	m_videoHeight.store(0, std::memory_order_relaxed);
	m_currentTimeMs.store(0, std::memory_order_relaxed);
	m_totalTimeMs.store(0, std::memory_order_relaxed);
	m_seekRequestMs.store(-1, std::memory_order_relaxed);
	m_seekable.store(false, std::memory_order_relaxed);
	m_videoQueue.reset();
	m_audioQueue.reset();
	m_subtitleQueue.reset();
	{
		std::lock_guard<std::mutex> lock(m_chapterMutex);
		m_chapterStartsMs.clear();
	}
	{
		std::lock_guard<std::mutex> lock(m_subtitleMutex);
		m_subtitleNames.clear();
		m_subtitleStreamIndexes.clear();
		m_subtitleCues.clear();
		m_pendingDvbClear.clear();
	}
	m_selectedSubtitle.store(-1, std::memory_order_relaxed);
	m_hasTeletext.store(false, std::memory_order_relaxed);
	{
		std::lock_guard<std::mutex> lock(m_frameMutex);
		m_frames.clear();
		m_queuedFrameBytes = 0;
		m_notificationPending = false;
		m_firstFramePresented = false;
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
	m_videoQueue.stop();
	m_audioQueue.stop();
	m_subtitleQueue.stop();
	m_input.cancel();
	if (m_thread.joinable())
		m_thread.join();
}

bool FfmpegPlayback::takeLatestFrame(QImage &frame, qint64 *ptsUs)
{
	std::lock_guard<std::mutex> lock(m_frameMutex);
	if (m_frames.empty())
		return false;

	/*
	 * Live presentation keeps the newest picture: hand over the last
	 * queued frame and drop the older ones.
	 */
	frame = std::move(m_frames.back().image);
	const qint64 framePtsUs = m_frames.back().ptsUs;
	++m_qualityDisplayed;
	m_firstFramePresented = true;
	m_queuedFrameBytes = 0;
	if (ptsUs)
		*ptsUs = framePtsUs;
	m_frames.clear();
	m_notificationPending = false;
	return true;
}

bool FfmpegPlayback::isFrameDue(qint64 framePtsUs, qint64 masterPtsUs,
				qint64 lagToleranceUs, qint64 leadToleranceUs)
{
	return framePtsUs != AV_NOPTS_VALUE && masterPtsUs != AV_NOPTS_VALUE &&
	       framePtsUs >= masterPtsUs - lagToleranceUs &&
	       framePtsUs <= masterPtsUs + leadToleranceUs;
}

bool FfmpegPlayback::takeFrameForPresentation(qint64 masterPtsUs,
						 QImage &frame, qint64 *ptsUs)
{
	std::lock_guard<std::mutex> lock(m_frameMutex);
	if (m_frames.empty())
		return false;

	/*
	 * Actively drop frames that fell outside the BT.1359-1
	 * acceptability window on the lag side: presenting them would only
	 * add A/V delay.  Frames still inside the window are presented in
	 * order, so a short sync excursion is absorbed instead of being
	 * skipped and counted as a drop.
	 */
	size_t dropCount = 0;
	while (!m_frames.empty()) {
		const qint64 frontPtsUs = m_frames.front().ptsUs;
		if (frontPtsUs == AV_NOPTS_VALUE ||
		    frontPtsUs < masterPtsUs - kVideoLagAcceptUs) {
			m_queuedFrameBytes -= m_frames.front().image.sizeInBytes();
			m_frames.pop_front();
			++dropCount;
		} else {
			break;
		}
	}
	m_frameQueueDrops.fetch_add(dropCount, std::memory_order_relaxed);
	if (m_frames.empty())
		return false;

	/*
	 * Present the oldest frame that has entered the lead side of the
	 * presentation gate; the lead side is the adaptive lead target,
	 * which starts at the full acceptability lead and slides toward
	 * the measured sync offset.  Frames further ahead of the audio
	 * clock simply wait for the clock to catch up.
	 *
	 * The first frame of a session is the exception: a live tune
	 * lands mid-GOP, so the first keyframe can sit far ahead of the
	 * audio clock, and waiting for the clock would keep the picture
	 * black for the GOP remainder.  Show it as soon as it is
	 * decoded; later frames follow the adaptive gate.
	 */
	if (m_firstFramePresented &&
	    !isFrameDue(m_frames.front().ptsUs, masterPtsUs,
			kVideoLagAcceptUs,
			m_leadTargetUs.load(std::memory_order_relaxed)))
		return false;

	const qint64 framePtsUs = m_frames.front().ptsUs;
	m_queuedFrameBytes -= m_frames.front().image.sizeInBytes();
	frame = std::move(m_frames.front().image);
	m_frames.pop_front();
	if (ptsUs)
		*ptsUs = framePtsUs;
	m_notificationPending = false;

	/*
	 * BT.1359-1 quality telemetry: classify the offset of the frame
	 * that is about to be presented.  A positive offset means the
	 * video leads the audio.
	 */
	++m_qualityDisplayed;
	m_firstFramePresented = true;
	const qint64 offsetUs = framePtsUs - masterPtsUs;
	if (offsetUs >= -kVideoLagDetectUs && offsetUs <= kVideoLeadDetectUs)
		++m_qualityInSyncDetect;
	if (offsetUs >= -kVideoLagAcceptUs && offsetUs <= kVideoLeadAcceptUs)
		++m_qualityInSyncAccept;
	return true;
}

void FfmpegPlayback::slideLeadTarget(qint64 meanOffsetUs)
{
	const qint64 current = m_leadTargetUs.load(std::memory_order_relaxed);
	qint64 target;
	if (meanOffsetUs > kLeadStableBandUs) {
		/* Still converging: video leads by more than the stable band,
		 * so slide down with the fast step. */
		target = meanOffsetUs - kLeadTargetStepUs;
	} else if (meanOffsetUs < -kLeadStableBandUs) {
		/* Sustained lag (system load): loosen slowly so a tight target
		 * does not keep producing lag spikes. */
		target = current + kLeadTargetStepSlowUs;
	} else {
		/* Converged: fine-tune toward zero at the slow rate. */
		target = meanOffsetUs - kLeadTargetStepSlowUs;
	}
	if (target < kLeadTargetFloorUs)
		target = kLeadTargetFloorUs;
	else if (target > kVideoLeadAcceptUs)
		target = kVideoLeadAcceptUs;
	m_leadTargetUs.store(target, std::memory_order_relaxed);
}

bool FfmpegPlayback::isLiveAudioStale(bool liveInput, bool audioActive,
				      bool audioSeen, qint64 silenceMs)
{
	return liveInput && audioActive && audioSeen && silenceMs >= 2000;
}

void FfmpegPlayback::markFramePresented(qint64 ptsUs)
{
	m_displayedVideoPtsUs.store(ptsUs, std::memory_order_relaxed);
	if (ptsUs == AV_NOPTS_VALUE) {
		const auto milliseconds =
		    std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now() - m_wallStart)
			.count();
		m_currentTimeMs.store(static_cast<qint64>(milliseconds),
				      std::memory_order_relaxed);
		return;
	}
	const qint64 anchor = firstPtsUs.load(std::memory_order_relaxed);
	if (anchor != AV_NOPTS_VALUE)
		m_currentTimeMs.store(seekOffsetMs.load(std::memory_order_relaxed) +
				      (ptsUs - anchor) / 1000,
				      std::memory_order_relaxed);
}

QSize FfmpegPlayback::videoSize() const
{
	return QSize(m_videoWidth.load(std::memory_order_relaxed),
		    m_videoHeight.load(std::memory_order_relaxed));
}

void FfmpegPlayback::pushFrame(QImage &&frame, qint64 ptsUs)
{
	bool notify = false;
	{
		std::lock_guard<std::mutex> lock(m_frameMutex);
		const qint64 frameBytes = frame.sizeInBytes();
		m_lastDecodedVideoPtsUs.store(ptsUs, std::memory_order_relaxed);

		/*
		 * Temporary experiment: identical to the proposed_patches
		 * queue policy.  When the queue is full or over budget the
		 * incoming frame is rejected and the frames already queued
		 * are kept, instead of dropping the oldest.  The startup
		 * grace and the too-late purge are removed so the policy
		 * matches proposed_patches exactly; they will be folded
		 * back in once this behaviour is confirmed.
		 */
		if (frameBytes > kMaxQueuedFrameBytes ||
		    m_frames.size() >= kMaxQueuedFrames ||
		    m_queuedFrameBytes + frameBytes > kMaxQueuedFrameBytes) {
			m_frameQueueDrops.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		m_queuedFrameBytes += frameBytes;
		m_frames.push_back({std::move(frame), ptsUs});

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

	const QByteArray forcedFormat = m_forcedFormat.toUtf8();
	const FfmpegInput::Status status = m_input.open(
	    m_path.toStdString(), kAnalyzeBytes, m_openDeadlineMs,
	    forcedFormat.isEmpty() ? nullptr : forcedFormat.constData());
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

	/*
	 * Container and stream metadata (title, artist, album, track
	 * number, ...) become available once the demuxer has analyzed
	 * the input; hand it to the widget so the caption and the
	 * window title mirror what the libVLC backend shows.
	 */
	{
		QMap<QString, QString> extracted;
		AVDictionaryEntry *entry = nullptr;
		while ((entry = av_dict_get(format->metadata, "", entry,
					   AV_DICT_IGNORE_SUFFIX))) {
			const QString key = QString::fromUtf8(entry->key);
			if (!extracted.contains(key))
				extracted.insert(key,
					       QString::fromUtf8(entry->value));
		}
		for (unsigned int i = 0; i < format->nb_streams; ++i) {
			AVDictionaryEntry *streamEntry = nullptr;
			while ((streamEntry = av_dict_get(
					format->streams[i]->metadata, "",
					streamEntry, AV_DICT_IGNORE_SUFFIX))) {
				const QString key =
				    QString::fromUtf8(streamEntry->key);
				if (!extracted.contains(key))
					extracted.insert(key,
						QString::fromUtf8(streamEntry->value));
			}
		}
		{
			std::lock_guard<std::mutex> lock(m_metadataMutex);
			m_metadata = extracted;
		}
		emit metadataChanged(m_generation);
	}

	/*
	 * Audio-only services are legitimate (radio channels, for example).
	 * A source without a video stream runs an audio-only session; only
	 * a source with neither video nor audio is an error.
	 */
	const int videoIndex =
	    av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	AVStream *videoStream = nullptr;
	AVCodecContext *codecContext = nullptr;
	FfmpegAcceleratorList accelerators;
	if (videoIndex >= 0) {
		videoStream = format->streams[videoIndex];
		const AVCodecParameters *parameters = videoStream->codecpar;
		m_videoWidth.store(parameters->width, std::memory_order_relaxed);
		m_videoHeight.store(parameters->height, std::memory_order_relaxed);
		emit videoSizeChanged(m_generation,
				      QSize(parameters->width, parameters->height));
		qInfo() << "FFmpeg backend: video" << parameters->width << "x"
			   << parameters->height << ", avg frame rate"
			   << av_q2d(videoStream->avg_frame_rate) << "fps, r frame rate"
			   << av_q2d(videoStream->r_frame_rate) << "fps";

		const AVCodec *decoder =
		    avcodec_find_decoder(parameters->codec_id);
		if (!decoder) {
			qWarning() << "FFmpeg backend: no decoder for stream"
				   << videoIndex << "codec" << parameters->codec_id;
			emit sessionFinished(m_generation, Error);
			return;
		}

		QStringList acceleratorFailures;
		// The environment variable wins over the config file, as at startup.
		QString gpuSelector =
			QString::fromLocal8Bit(qgetenv("KAFFEINE_FFMPEG_GPU"));
		if (gpuSelector.isEmpty())
			gpuSelector = Configuration::instance()->getFfmpegGpuSelector();
		accelerators = ffmpegHardwareAcceleratorCandidates(gpuSelector);
		for (const auto &candidate : accelerators) {
			QString error;
			if (!candidate->initialize(error)) {
				acceleratorFailures.append(
					QStringLiteral("%1 device: %2").arg(candidate->name(), error));
				continue;
			}
			if (!candidate->supports(decoder)) {
				acceleratorFailures.append(
					QStringLiteral("%1: codec has no matching hardware config")
						.arg(candidate->name()));
				continue;
			}
			qInfo() << "FFmpeg backend: detected" << candidate->name()
				<< "device for" << decoder->name;
		}

		AVCodecContext *hardwareContext = avcodec_alloc_context3(decoder);
		if (hardwareContext &&
		    avcodec_parameters_to_context(hardwareContext, parameters) >= 0 &&
		    configureFfmpegHardwareContext(hardwareContext, accelerators)) {
			const int openResult = avcodec_open2(hardwareContext, decoder, nullptr);
			if (openResult >= 0) {
				codecContext = hardwareContext;
			} else {
				char message[AV_ERROR_MAX_STRING_SIZE] = {};
				av_strerror(openResult, message, sizeof(message));
				acceleratorFailures.append(
					QStringLiteral("hardware decoder open: %1")
						.arg(QString::fromLocal8Bit(message)));
			}
		}
		if (codecContext) {
			hardwareContext = nullptr;
		} else {
			avcodec_free_context(&hardwareContext);
			if (gpuSelector == QLatin1String("none")) {
				qInfo() << "FFmpeg backend: using software video decoder";
			} else {
				qInfo() << "FFmpeg backend: no hardware decoder opened;"
					   << " using software. Candidates:"
					   << acceleratorFailures.join(", ");
			}
		}

		if (!codecContext) {
			codecContext = avcodec_alloc_context3(decoder);
			if (!codecContext ||
			    avcodec_parameters_to_context(codecContext, parameters) < 0 ||
			    avcodec_open2(codecContext, decoder, nullptr) < 0) {
				qWarning() << "FFmpeg backend: cannot open decoder for stream"
					   << videoIndex;
				avcodec_free_context(&codecContext);
				emit sessionFinished(m_generation, Error);
				return;
			}
		}
	}

	/*
	 * Undecodable video packets are skipped, not fatal: weak signal
	 * or a mid-stream start produce bursts of corrupt packets that
	 * recover at the next keyframe (measured up to 56 consecutive on
	 * live DVB-C captures), so video must never be disabled for a
	 * streak alone.  The counter only rate-limits the warning.
	 */
	int videoSendErrors = 0;

	/*
	 * Audio: decode the first audio stream into the ALSA sink.  A
	 * failed sink is not fatal: the failure is reported once and the
	 * video keeps running on its own clock.
	 */
	int audioIndex =
	    av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (videoIndex < 0 && audioIndex < 0) {
		qWarning() << "FFmpeg backend: no video or audio stream in" << m_path;
		emit sessionFinished(m_generation, Error);
		return;
	}
	if (videoIndex < 0)
		qInfo() << "FFmpeg backend: audio-only session for" << m_path;

	AVCodecContext *audioCodecContext = nullptr;
	AVStream *audioStream = nullptr;
	bool audioActive = false;
	bool audioSeen = false;
	bool audioSilenceFallback = false;
	int audioSendErrors = 0;
	auto lastAudioPacketAt = std::chrono::steady_clock::now();
	/*
	 * A retune can move audio to another PID.  Validate that PID by
	 * decoding one frame from it before committing the switch, so a
	 * stream that cannot be decoded never replaces the working one.
	 */
	AVCodecContext *candidateAudioCodecContext = nullptr;
	int candidateAudioIndex = -1;
	int candidateAudioPackets = 0;
	int candidateAudioSendErrors = 0;
	int rejectedAudioIndex = -1;
	if (audioIndex >= 0) {
		audioStream = format->streams[audioIndex];
		const AVCodec *audioDecoder =
		    avcodec_find_decoder(audioStream->codecpar->codec_id);
		if (audioDecoder) {
			AVCodecContext *audioContext =
			    avcodec_alloc_context3(audioDecoder);
			if (audioContext &&
			    avcodec_parameters_to_context(audioContext,
							    audioStream->codecpar) >= 0 &&
			    avcodec_open2(audioContext, audioDecoder,
					    nullptr) >= 0) {
				audioCodecContext = audioContext;
			} else {
				qWarning() << "FFmpeg backend: cannot open the audio decoder for stream" << audioIndex;
				avcodec_free_context(&audioContext);
			}
		} else {
			qWarning() << "FFmpeg backend: no audio decoder for stream" << audioIndex;
		}
	}

	if (audioCodecContext) {
		QString device;
		{
			std::lock_guard<std::mutex> lock(m_audioSettingsMutex);
			device = m_audioDevice;
		}
		if (m_audio.open(device, audioStream->codecpar) ==
		    FfmpegAudio::OpenResult::Ok) {
			audioActive = true;
		} else {
			qWarning() << "FFmpeg backend: audio sink unavailable, continuing video-only";
			avcodec_free_context(&audioCodecContext);
			audioCodecContext = nullptr;
		}
	}

	/*
	 * Enumerate every audio stream for track selection.  The names
	 * come from the stream metadata, like the subtitle listing below.
	 */
	{
		QStringList audioNames;
		QVector<int> audioIndexes;
		for (unsigned int i = 0; i < format->nb_streams; ++i) {
			AVStream *stream = format->streams[i];
			if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
				continue;
			if (!avcodec_find_decoder(stream->codecpar->codec_id))
				continue;
			AVDictionaryEntry *title = av_dict_get(
				stream->metadata, "title", nullptr, 0);
			AVDictionaryEntry *language = av_dict_get(
				stream->metadata, "language", nullptr, 0);
			QString name = title ? QString::fromUtf8(title->value)
						      : QString();
			if (name.isEmpty() && language)
				name = QString::fromUtf8(language->value);
			if (name.isEmpty())
				name = QStringLiteral("Audio %1").arg(audioNames.size() + 1);
			audioNames.append(name);
			audioIndexes.append(static_cast<int>(i));
		}
		{
			std::lock_guard<std::mutex> lock(m_audioStreamsMutex);
			m_audioStreamNames = audioNames;
			m_audioStreamIndexes = audioIndexes;
			m_selectedAudioStream.store(
				audioIndex >= 0 ? audioIndexes.indexOf(audioIndex) : -1,
				std::memory_order_relaxed);
		}
		emit audioStreamsChanged(m_generation);
	}

	if (format->duration > 0)
		m_totalTimeMs.store(format->duration / 1000, std::memory_order_relaxed);

	std::vector<std::pair<int, AVCodecContext *>> subtitleDecoders;
	std::vector<quint64> subtitlePacketCounts;
	std::vector<quint64> subtitleDecodedCounts;
	std::vector<quint64> subtitleRectCounts;
	std::vector<quint64> subtitleTimestampCounts;
	std::vector<quint64> subtitleCueCounts;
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
		subtitlePacketCounts.push_back(0);
		subtitleDecodedCounts.push_back(0);
		subtitleRectCounts.push_back(0);
		subtitleTimestampCounts.push_back(0);
		subtitleCueCounts.push_back(0);
		if (stream->codecpar->codec_id == AV_CODEC_ID_DVB_TELETEXT)
			m_hasTeletext.store(true, std::memory_order_relaxed);
	}
	{
		std::lock_guard<std::mutex> lock(m_subtitleMutex);
		m_subtitleNames = subtitleNames;
		m_subtitleStreamIndexes = subtitleStreamIndexes;
		m_subtitleCues.clear();
		m_pendingDvbClear.clear();
	}
	std::vector<quint64> lastPacketReport = subtitlePacketCounts;
	m_selectedSubtitle.store(-1, std::memory_order_relaxed);
	{
		// Temporary test scaffolding (test commit only): preselect a track by
		// name for deterministic headless runs; "off" deselects everything.
		const QString testSubtitle = qEnvironmentVariable("KAFF_TEST_SUBTITLE");
		if (!testSubtitle.isEmpty())
			setCurrentSubtitle(testSubtitle == QLatin1String("off") ? -1 :
					     subtitleNames.indexOf(testSubtitle));
	}
	emit subtitlesChanged(m_generation);
	auto freeSubtitleDecoders = [&] {
		for (auto &decoder : subtitleDecoders)
			avcodec_free_context(&decoder.second);
	};

	AVPacket *packet = av_packet_alloc();
	AVFrame *frame = av_frame_alloc();
	AVFrame *audioFrame = av_frame_alloc();
	if (!packet || !frame || !audioFrame) {
		av_packet_free(&packet);
		av_frame_free(&frame);
		av_frame_free(&audioFrame);
		m_audio.close();
		avcodec_free_context(&audioCodecContext);
		avcodec_free_context(&codecContext);
		freeSubtitleDecoders();
		emit sessionFinished(m_generation, Error);
		return;
	}

	SwsContext *swscaleContext = nullptr;
	int64_t firstPts = AV_NOPTS_VALUE;
	bool firstCueLogged = false;
	auto lastSubtitleReport = std::chrono::steady_clock::now();
	std::atomic<bool> endOfStream{false};
	std::atomic<bool> failed{false};

	/*
	 * Converts one decoded frame to ARGB32 and queues it.  The
	 * presentation time is relative to the first decoded frame, with
	 * a wall-clock fallback for streams without timestamps.
	 */
	/*
	 * Returns a system-memory frame for `decodedFrame`: the frame
	 * itself when it is already in system memory, or a transferred
	 * copy otherwise.  Returns null on failure and sets `failed`.
	 */
	auto toSystemFrame = [&](AVFrame *decodedFrame) -> AVFrame * {
		if (!decodedFrame->hw_frames_ctx)
			return decodedFrame;
		AVFrame *transferFrame = av_frame_alloc();
		if (!transferFrame ||
		    av_hwframe_transfer_data(transferFrame, decodedFrame, 0) < 0 ||
		    av_frame_copy_props(transferFrame, decodedFrame) < 0) {
			qWarning() << "FFmpeg backend: failed to transfer a hardware-decoded frame";
			failed = true;
			av_frame_free(&transferFrame);
			return nullptr;
		}
		return transferFrame;
	};

	bool loggedDecodeMode = false;
	auto convert = [&](AVFrame *decodedFrame) {
		if (!loggedDecodeMode) {
			if (decodedFrame->hw_frames_ctx) {
				const auto *frames = reinterpret_cast<const AVHWFramesContext *>(
					decodedFrame->hw_frames_ctx->data);
				const auto *device = frames ? frames->device_ctx : nullptr;
				if (device)
					qInfo() << "FFmpeg backend: decoding with"
						<< av_hwdevice_get_type_name(device->type);
			} else {
				qInfo() << "FFmpeg backend: decoding with software pixel format";
			}
			loggedDecodeMode = true;
		}
		const bool frameTransferred = decodedFrame->hw_frames_ctx;
		if (frameTransferred) {
			AVFrame *systemFrame = toSystemFrame(decodedFrame);
			if (!systemFrame)
				return;
			decodedFrame = systemFrame;
		}
		/* sws_getCachedContext() reuses the context while the frame
		 * geometry/format do not change and reconfigures it when they
		 * do, so a mid-stream format change cannot leak or crash. */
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
			if (frameTransferred)
				av_frame_free(&decodedFrame);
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
			failed.store(true, std::memory_order_release);
			return;
		}

		qint64 framePtsUs = AV_NOPTS_VALUE;
		const int64_t pts = decodedFrame->best_effort_timestamp;
		if (pts != AV_NOPTS_VALUE) {
			/* Filter-graph frames carry their own time base;
			 * fall back to the stream's when it is unset. */
			const AVRational ptsTimeBase =
			    decodedFrame->time_base.num > 0 &&
				    decodedFrame->time_base.den > 0
				? decodedFrame->time_base
				: videoStream->time_base;
			if (firstPts == AV_NOPTS_VALUE) {
				firstPts = pts;
				firstPtsUs.store(av_rescale_q(pts, ptsTimeBase, AV_TIME_BASE_Q), std::memory_order_relaxed);
			}
			framePtsUs = av_rescale_q(pts, ptsTimeBase, AV_TIME_BASE_Q);
		}

		/* Add frame to the playback queue */
		pushFrame(std::move(image), framePtsUs);

		/*
		 * Pace decoding against playback: the decoded picture must not
		 * run further ahead of the audio clock than the frame queue can
		 * hold, or the queue overflows and frames get dropped.  Before
		 * the audio sink is running (or on audio-less sources) the wall
		 * clock keeps the startup from running away.
		 */
		if (framePtsUs != AV_NOPTS_VALUE) {
			const qint64 firstUs = firstPtsUs.load(std::memory_order_relaxed);
			const quint64 generationAtFrame = m_decodeGeneration.load(std::memory_order_acquire);
			const auto paceDeadline =
			    std::chrono::steady_clock::now() +
			    std::chrono::milliseconds(kVideoPaceMaxWaitMs);
			while (!m_cancelRequested.load(std::memory_order_acquire) &&
			       !endOfStream.load(std::memory_order_acquire) &&
			       !failed.load(std::memory_order_acquire) &&
			       m_decodeGeneration.load(std::memory_order_relaxed) == generationAtFrame) {
				qint64 limitUs = AV_NOPTS_VALUE;
				const qint64 clockUs = m_audioClockPtsUs.load(std::memory_order_relaxed);
				if (clockUs != AV_NOPTS_VALUE)
					limitUs = clockUs + kVideoDecodeLeadUs;
				else if (firstUs != AV_NOPTS_VALUE && framePtsUs >= firstUs) {
					const qint64 wallUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - m_wallStart).count();
					limitUs = wallUs + kVideoDecodeLeadUs + firstUs;
				}
				if (limitUs == AV_NOPTS_VALUE || framePtsUs <= limitUs)
					break;
				if (std::chrono::steady_clock::now() >= paceDeadline)
					break;
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
		}

		if (frameTransferred)
			av_frame_free(&decodedFrame);
	};

	/*
	 * Deinterlacing runs as an avfilter graph between the decoder and
	 * the colour conversion.  The mode can change at any time; the
	 * graph is rebuilt when it does, which is rare enough to be
	 * cheap.  Modes 2 (bob) and 5 (yadif2x) emit both fields as separate frames,
	 * which doubles the frame rate and keeps field-accurate
	 * presentation times; every other active mode uses yadif's
	 * frame mode.  Mode 1 (discard) has no FFmpeg equivalent.
	 */
	AVFilterGraph *deinterlaceGraph = nullptr;
	AVFilterContext *deinterlaceSource = nullptr;
	AVFilterContext *deinterlaceFilterContext = nullptr;
	AVFilterContext *deinterlaceSink = nullptr;
	int appliedDeinterlaceMode = -1;
	bool deinterlaceBuildFailed = false;
	bool discardDeinterlaceWarned = false;

	auto destroyDeinterlaceGraph = [&]() {
		avfilter_graph_free(&deinterlaceGraph);
		deinterlaceSource = nullptr;
		deinterlaceFilterContext = nullptr;
		deinterlaceSink = nullptr;
	};

	auto buildDeinterlaceGraph = [&](const AVFrame &sourceFrame) -> bool {
		/* Bob and yadif2x emit both fields as separate frames.
		 * Use the mode captured when this graph was requested. */
		const bool fieldMode =
		    appliedDeinterlaceMode == 2 || appliedDeinterlaceMode == 5;
		const char *args = fieldMode ? "mode=send_field" : nullptr;
		/* The buffer source needs the source geometry and time base
		 * at creation time; take them from the first decoded
		 * frame. */
		const AVPixFmtDescriptor *sourceFormat = av_pix_fmt_desc_get(
		    static_cast<AVPixelFormat>(sourceFrame.format));
		if (!sourceFormat) {
			qWarning() << "FFmpeg backend: cannot deinterlace an unknown pixel format";
			deinterlaceBuildFailed = true;
			return false;
		}
		AVRational sourceTimeBase = sourceFrame.time_base;
		if (sourceTimeBase.num <= 0 || sourceTimeBase.den <= 0)
			sourceTimeBase = videoStream->time_base;
		const QString sourceArgs =
		    QString("pix_fmt=%1:width=%2:height=%3:time_base=%4/%5")
			.arg(QString::fromLatin1(sourceFormat->name))
			.arg(sourceFrame.width)
			.arg(sourceFrame.height)
			.arg(sourceTimeBase.num)
			.arg(sourceTimeBase.den);
		const QByteArray sourceArgsUtf8 = sourceArgs.toUtf8();
		deinterlaceBuildFailed = false;
		deinterlaceGraph = avfilter_graph_alloc();
		if (!deinterlaceGraph) {
			qWarning() << "FFmpeg backend: cannot allocate the deinterlace filter graph";
			deinterlaceBuildFailed = true;
			return false;
		}
		const AVFilter *sourceFilter = avfilter_get_by_name("buffer");
		const AVFilter *yadifFilter = avfilter_get_by_name("yadif");
		const AVFilter *sinkFilter = avfilter_get_by_name("buffersink");
		int ret = avfilter_graph_create_filter(
		    &deinterlaceSource, sourceFilter, "deint_source",
		    sourceArgsUtf8.constData(), nullptr, deinterlaceGraph);
		if (ret >= 0)
			ret = avfilter_graph_create_filter(
			    &deinterlaceFilterContext, yadifFilter, "yadif",
			    args, nullptr, deinterlaceGraph);
		if (ret >= 0)
			ret = avfilter_graph_create_filter(&deinterlaceSink,
							       sinkFilter, "deint_sink",
							       nullptr, nullptr,
							       deinterlaceGraph);
		if (ret < 0 ||
		    avfilter_link(deinterlaceSource, 0, deinterlaceFilterContext,
				 0) < 0 ||
		    avfilter_link(deinterlaceFilterContext, 0, deinterlaceSink,
				 0) < 0 ||
		    avfilter_graph_config(deinterlaceGraph, nullptr) < 0) {
			qWarning() << "FFmpeg backend: cannot set up the yadif deinterlace filter";
			deinterlaceBuildFailed = true;
			destroyDeinterlaceGraph();
			return false;
		}
		qInfo() << "FFmpeg backend: deinterlacing with"
			<< (fieldMode ? "yadif=mode=send_field" : "yadif");
		return true;
	};

	auto deliverVideoFrame = [&](AVFrame *decodedFrame) {
		const int mode = m_deinterlaceMode.load(std::memory_order_relaxed);
		if (mode != appliedDeinterlaceMode) {
			appliedDeinterlaceMode = mode;
			destroyDeinterlaceGraph();
			if (mode == 1) {
				/* No FFmpeg equivalent: passthrough, warn once. */
				if (!discardDeinterlaceWarned) {
					discardDeinterlaceWarned = true;
					qWarning() << "FFmpeg backend: deinterlace mode"
							 " \"discard\" has no FFmpeg equivalent;"
							 " showing progressive frames";
				}
			}
			deinterlaceBuildFailed = false;
		}
		if (mode < 2 || deinterlaceBuildFailed) {
			convert(decodedFrame);
			return;
		}
		const bool systemFrameOwned = decodedFrame->hw_frames_ctx;
		AVFrame *systemFrame = toSystemFrame(decodedFrame);
		if (!systemFrame)
			return;
		if (!deinterlaceGraph && !buildDeinterlaceGraph(*systemFrame)) {
			/* buildDeinterlaceGraph() has warned. */
			convert(systemFrame);
			if (systemFrameOwned)
				av_frame_free(&systemFrame);
			return;
		}
		AVFrame *graphFrame = av_frame_clone(systemFrame);
		const int addRet = graphFrame
					  ? av_buffersrc_add_frame(deinterlaceSource, graphFrame)
					  : AVERROR(EINVAL);
		/* On success the graph took ownership of the reference and
		 * reset the frame; on failure the frame is untouched. */
		av_frame_free(&graphFrame);
		if (addRet < 0) {
			qWarning() << "FFmpeg backend: cannot feed the deinterlace filter";
			failed = true;
			if (systemFrameOwned)
				av_frame_free(&systemFrame);
			return;
		}
		AVFrame *sinkFrame = av_frame_alloc();
		while (!m_cancelRequested.load(std::memory_order_acquire) &&
		       av_buffersink_get_frame(deinterlaceSink, sinkFrame) >= 0) {
			/* Yadif changes the time base. AVFrame::time_base may be
			 * unset or retain the input value; use the sink's time base. */
			sinkFrame->time_base = av_buffersink_get_time_base(deinterlaceSink);
			sinkFrame->best_effort_timestamp = sinkFrame->pts;
			convert(sinkFrame);
			av_frame_unref(sinkFrame);
		}
		av_frame_free(&sinkFrame);
		if (systemFrameOwned)
			av_frame_free(&systemFrame);
	};

	/* Resamples one decoded audio frame into the negotiated PCM and
	 * hands it to the ALSA sink.  The write paces this worker, which
	 * keeps live video and audio in step. */
	auto writeAudio = [&](AVFrame *decodedFrame) {
		if (m_paused.load(std::memory_order_acquire))
			return;
		qint64 ptsUs = AV_NOPTS_VALUE;
		const int64_t pts = decodedFrame->best_effort_timestamp;
		if (pts != AV_NOPTS_VALUE) {
			ptsUs = av_rescale_q(pts, audioStream->time_base,
					     AV_TIME_BASE_Q);
		}
		if (!m_audio.writeFrame(decodedFrame, ptsUs) &&
		    m_audio.sinkDisabled())
			audioActive = false;
		const qint64 anchorUs = m_audio.anchorPtsUs();
		if (anchorUs != AV_NOPTS_VALUE)
			m_audioClockPtsUs.store(anchorUs + m_audio.positionUs(),
						std::memory_order_relaxed);
	};
	/*
	 * One worker per stream: the demultiplexer loop below only reads
	 * packets and routes them to the bounded queues, while video,
	 * audio and subtitle decoding run in parallel here.  Each worker
	 * owns its decoders and flushes them when a seek bumps
	 * m_decodeGeneration.
	 */
	auto videoWorker = [&]() {
		quint64 lastGeneration = m_decodeGeneration.load(std::memory_order_acquire);
		while (true) {
			AVPacket *packet = m_videoQueue.pop();
			if (!packet)
				break;
			if (m_cancelRequested.load(std::memory_order_acquire)) {
				av_packet_free(&packet);
				break;
			}
			const quint64 generation = m_decodeGeneration.load(std::memory_order_acquire);
			if (generation != lastGeneration) {
				lastGeneration = generation;
				/*
				 * A seek moved the timeline: reset it,
				 * flush the decoder and drop the frames
				 * it still holds.
				 */
				seekOffsetMs.store(m_seekTargetMs.load(std::memory_order_relaxed), std::memory_order_relaxed);
				firstPts = AV_NOPTS_VALUE;
				firstPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
				if (codecContext)
					avcodec_flush_buffers(codecContext);
				/* Discard delayed filter frames from the old timeline. */
				destroyDeinterlaceGraph();
				av_packet_free(&packet);
				continue;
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
						deliverVideoFrame(frame);
					av_frame_unref(frame);
				}

				while (!failed.load(std::memory_order_acquire) &&
				       !m_cancelRequested.load(std::memory_order_acquire) &&
				       avcodec_receive_frame(codecContext, frame) == 0) {
					deliverVideoFrame(frame);
					av_frame_unref(frame);
				}
			}
			av_packet_free(&packet);
		}
		/*
		 * On a clean end of stream flush the decoder so the frames
		 * it still holds get out; cancel and errors skip the
		 * flush.
		 */
		if (codecContext &&
		    endOfStream.load(std::memory_order_acquire) &&
		    !failed.load(std::memory_order_acquire) &&
		    !m_cancelRequested.load(std::memory_order_acquire)) {
			avcodec_send_packet(codecContext, nullptr);
			while (!m_cancelRequested.load(std::memory_order_acquire) &&
			       avcodec_receive_frame(codecContext, frame) == 0) {
				deliverVideoFrame(frame);
				av_frame_unref(frame);
			}
			if (deinterlaceGraph &&
			    !m_cancelRequested.load(std::memory_order_acquire)) {
				/* Flush the frames the filter still holds. */
				if (av_buffersrc_add_frame(deinterlaceSource, nullptr) < 0)
					qWarning() << "FFmpeg backend: cannot flush the deinterlace filter";
				while (!m_cancelRequested.load(std::memory_order_acquire) &&
				       av_buffersink_get_frame(deinterlaceSink, frame) >= 0) {
					frame->time_base = av_buffersink_get_time_base(deinterlaceSink);
					frame->best_effort_timestamp = frame->pts;
					convert(frame);
					av_frame_unref(frame);
				}
			}
		}
	};

	auto audioWorker = [&]() {
		quint64 lastGeneration = m_decodeGeneration.load(std::memory_order_acquire);
		while (true) {
			AVPacket *packet = nullptr;
			const PacketQueue::PopResult result = m_audioQueue.pop(packet, std::chrono::milliseconds(250));
			if (result == PacketQueue::PopResult::Finished)
				break;
			if (result == PacketQueue::PopResult::Packet) {
				if (m_cancelRequested.load(std::memory_order_acquire)) {
					av_packet_free(&packet);
					break;
				}
				const quint64 generation = m_decodeGeneration.load(std::memory_order_acquire);
				if (generation != lastGeneration) {
					lastGeneration = generation;
					/*
					 * A seek moved the timeline: flush
					 * the audio decoder, drop the
					 * candidate stream state and the
					 * sink clock anchor.
					 */
					if (audioCodecContext)
						avcodec_flush_buffers(audioCodecContext);
					avcodec_free_context(&candidateAudioCodecContext);
					candidateAudioIndex = -1;
					candidateAudioPackets = 0;
					candidateAudioSendErrors = 0;
					rejectedAudioIndex = -1;
					audioSeen = false;
					av_packet_free(&packet);
					continue;
				}
				m_audio.setPaused(m_paused.load(std::memory_order_acquire));
				if (audioActive && packet->stream_index == audioIndex) {
					audioSeen = true;
					lastAudioPacketAt = std::chrono::steady_clock::now();
				}
				if (liveInput && audioSilenceFallback && !audioActive &&
				    packet->stream_index == audioIndex) {
					QString device;
					{
						std::lock_guard<std::mutex> lock(m_audioSettingsMutex);
						device = m_audioDevice;
					}
					audioActive = audioCodecContext &&
						m_audio.open(device, audioStream->codecpar) ==
							FfmpegAudio::OpenResult::Ok;
					audioSilenceFallback = false;
					if (audioActive) {
						lastAudioPacketAt = std::chrono::steady_clock::now();
						audioSeen = true;
						m_audio.setPaused(m_paused.load(std::memory_order_acquire));
						qInfo() << "FFmpeg backend: live audio packets resumed on stream"
							<< audioIndex;
					} else {
						qWarning() << "FFmpeg backend: cannot reopen live audio after packet resumption";
					}
				}
				bool audioPacketHandled = false;
				const int requestedAudio =
				    m_requestedAudioStream.load(std::memory_order_relaxed);
				if ((liveInput || requestedAudio >= 0) &&
				    packet->stream_index >= 0 &&
				    packet->stream_index <
					static_cast<int>(format->nb_streams) &&
				    format->streams[packet->stream_index]->codecpar->
					codec_type == AVMEDIA_TYPE_AUDIO &&
				    packet->stream_index != audioIndex &&
				    packet->stream_index != rejectedAudioIndex &&
				    (requestedAudio < 0 ||
					     packet->stream_index == requestedAudio)) {
					if (packet->stream_index != candidateAudioIndex) {
						avcodec_free_context(&candidateAudioCodecContext);
						candidateAudioIndex = packet->stream_index;
						candidateAudioPackets = 0;
						candidateAudioSendErrors = 0;
						AVStream *candidateStream =
						    format->streams[candidateAudioIndex];
						const AVCodec *decoder =
						    avcodec_find_decoder(candidateStream->codecpar->
										   codec_id);
						candidateAudioCodecContext =
						    decoder
							? avcodec_alloc_context3(decoder)
							: nullptr;
						if (!candidateAudioCodecContext ||
						    avcodec_parameters_to_context(
								candidateAudioCodecContext,
								candidateStream->codecpar) < 0 ||
						    avcodec_open2(candidateAudioCodecContext, decoder,
								    nullptr) < 0) {
							qWarning() << "FFmpeg backend: cannot open candidate live audio stream"
								   << candidateAudioIndex
								   << "PID" << candidateStream->id
								   << "codec" << candidateStream->codecpar->codec_id
								   << "; keeping stream" << audioIndex;
							if (m_requestedAudioStream.load(std::memory_order_relaxed)
								== candidateAudioIndex) {
								m_requestedAudioStream.store(-1, std::memory_order_relaxed);
								emit audioStreamsChanged(m_generation);
							}
							rejectedAudioIndex = candidateAudioIndex;
							avcodec_free_context(&candidateAudioCodecContext);
							candidateAudioIndex = -1;
						} else {
							qInfo() << "FFmpeg backend: validating candidate live audio stream"
								<< candidateAudioIndex
								<< "PID" << candidateStream->id
								<< "codec" << candidateStream->codecpar->codec_id;
						}
					}

					if (candidateAudioCodecContext &&
					    candidateAudioIndex == packet->stream_index) {
						++candidateAudioPackets;
						av_frame_unref(audioFrame);
						int sendResult = avcodec_send_packet(
							candidateAudioCodecContext, packet);
						bool packetSent = sendResult == 0;
						bool candidateFrameReady = false;
						if (sendResult == AVERROR(EAGAIN)) {
							candidateFrameReady = avcodec_receive_frame(
								candidateAudioCodecContext,
								audioFrame) == 0;
							if (!candidateFrameReady) {
								sendResult = avcodec_send_packet(
									candidateAudioCodecContext,
									packet);
								packetSent = sendResult == 0;
							}
						}
						if (!candidateFrameReady && packetSent)
							candidateFrameReady = avcodec_receive_frame(
								candidateAudioCodecContext,
								audioFrame) == 0;
						if (sendResult < 0 && sendResult != AVERROR(EAGAIN))
							++candidateAudioSendErrors;

						if (candidateFrameReady) {
							AVStream *candidateStream =
								format->streams[candidateAudioIndex];
							AVCodecParameters *candidateParameters =
								avcodec_parameters_alloc();
							bool parametersReady =
							    candidateParameters &&
							    avcodec_parameters_copy(candidateParameters,
										    candidateStream->
											codecpar) >= 0;
							const int sampleRate =
								audioFrame->sample_rate > 0
									? audioFrame->sample_rate
									: candidateAudioCodecContext->
										  sample_rate;
							const AVSampleFormat sampleFormat =
								audioFrame->format >= 0
									? static_cast<AVSampleFormat>(
										    audioFrame->format)
									: candidateAudioCodecContext->
										  sample_fmt;
							const AVChannelLayout *channelLayout =
								audioFrame->ch_layout.nb_channels > 0
									? &audioFrame->ch_layout
									: &candidateAudioCodecContext->
										  ch_layout;
							const int channelCount = channelLayout->nb_channels;
							parametersReady = parametersReady &&
								sampleRate > 0 &&
								sampleFormat != AV_SAMPLE_FMT_NONE &&
								channelLayout->nb_channels > 0;
							if (parametersReady) {
								candidateParameters->sample_rate =
									sampleRate;
								candidateParameters->format =
									sampleFormat;
								av_channel_layout_uninit(
									&candidateParameters->ch_layout);
								parametersReady =
								    av_channel_layout_copy(
										&candidateParameters->ch_layout,
										channelLayout) >= 0;
							}

							const bool previousAudioActive = audioActive;
							AVStream *previousAudioStream = audioStream;
							QString device;
							{
								std::lock_guard<std::mutex>
								    lock(m_audioSettingsMutex);
								device = m_audioDevice;
							}
							const bool sinkOpened = parametersReady &&
							    m_audio.open(device, candidateParameters) ==
							    FfmpegAudio::OpenResult::Ok;
							if (sinkOpened) {
								AVCodecContext *previousAudioCodec =
									audioCodecContext;
								audioCodecContext =
									candidateAudioCodecContext;
								candidateAudioCodecContext = nullptr;
								audioIndex = candidateAudioIndex;
								audioStream = candidateStream;
								audioActive = true;
								audioSendErrors = 0;
								m_audioClockPtsUs.store(AV_NOPTS_VALUE,
										std::memory_order_relaxed);
								m_audio.setPaused(m_paused.load(
									std::memory_order_acquire));
								writeAudio(audioFrame);
								av_frame_unref(audioFrame);
								audioPacketHandled = packetSent;
								while (avcodec_receive_frame(audioCodecContext,
										audioFrame) == 0) {
									writeAudio(audioFrame);
									av_frame_unref(audioFrame);
								}
								avcodec_free_context(&previousAudioCodec);
								{
									std::lock_guard<std::mutex> lock(m_audioStreamsMutex);
									const int position = m_audioStreamIndexes.indexOf(audioIndex);
									m_selectedAudioStream.store(position >= 0 ? position : -1,
												    std::memory_order_relaxed);
								}
								m_requestedAudioStream.store(-1, std::memory_order_relaxed);
								qInfo() << "FFmpeg backend: switched audio to stream"
									<< audioIndex
									<< "PID" << audioStream->id
									<< "codec" << audioStream->codecpar->
										codec_id
									<< "input" << sampleRate << "Hz"
									<< channelCount << "channel(s)";
								emit audioStreamsChanged(m_generation);
							} else {
								bool restored = previousAudioActive;
								if (parametersReady && previousAudioActive &&
								    previousAudioStream) {
									restored =
									    m_audio.open(device,
											previousAudioStream->
											codecpar) ==
										FfmpegAudio::OpenResult::Ok;
									if (restored)
										m_audio.setPaused(m_paused.load(
											std::memory_order_acquire));
								}
								audioActive = restored;
								qWarning() << "FFmpeg backend: selected live audio stream"
									   << candidateAudioIndex
									   << "PID" << candidateStream->id
									   << (parametersReady
										   ? "could not open a sink after decoding;"
										   : "decoded frame has incomplete audio parameters;")
									   << (restored
										   ? "retained the previous audio stream"
										   : "no active audio path could be restored");
							}
							avcodec_parameters_free(&candidateParameters);
							av_frame_unref(audioFrame);
							if (m_requestedAudioStream.load(std::memory_order_relaxed)
								== candidateAudioIndex) {
								m_requestedAudioStream.store(-1, std::memory_order_relaxed);
								emit audioStreamsChanged(m_generation);
							}
							rejectedAudioIndex = candidateAudioIndex;
							avcodec_free_context(&candidateAudioCodecContext);
							candidateAudioIndex = -1;
							candidateAudioPackets = 0;
						} else if (candidateAudioSendErrors >= kMaxAudioSendErrors ||
							   candidateAudioPackets >= 32) {
							qWarning() << "FFmpeg backend: live audio candidate stream"
								   << candidateAudioIndex << "PID"
								   << format->streams[candidateAudioIndex]->id
								   << "did not decode a frame; keeping stream" << audioIndex;
							if (m_requestedAudioStream.load(std::memory_order_relaxed)
								== candidateAudioIndex) {
								m_requestedAudioStream.store(-1, std::memory_order_relaxed);
								emit audioStreamsChanged(m_generation);
							}
							rejectedAudioIndex = candidateAudioIndex;
							avcodec_free_context(&candidateAudioCodecContext);
							candidateAudioIndex = -1;
							candidateAudioPackets = 0;
						}
					}
				}

				if (audioActive && packet->stream_index == audioIndex &&
				    !audioPacketHandled) {
					/*
					 * Same send/drain pattern as the video decoder, but a
					 * single bad packet must not silence a noisy stream:
					 * skip it and only disable audio after a streak of
					 * consecutive failures.
					 */
					for (;;) {
						const int sendRet =
						    avcodec_send_packet(audioCodecContext, packet);
						if (sendRet == 0) {
							audioSendErrors = 0;
							break;
						}
						if (sendRet != AVERROR(EAGAIN)) {
							if (++audioSendErrors >= kMaxAudioSendErrors) {
								qWarning() << "FFmpeg backend: cannot decode an audio packet, disabling audio";
								audioActive = false;
								break;
							}
							qWarning() << "FFmpeg backend: dropping an undecodable audio packet ("
								   << audioSendErrors << "/" << kMaxAudioSendErrors
								   << ")";
							break;
						}
						if (avcodec_receive_frame(audioCodecContext, audioFrame) < 0)
							break;
						writeAudio(audioFrame);
						av_frame_unref(audioFrame);
					}

					while (audioActive &&
					       !m_cancelRequested.load(std::memory_order_acquire) &&
					       avcodec_receive_frame(audioCodecContext, audioFrame) == 0) {
						writeAudio(audioFrame);
						av_frame_unref(audioFrame);
					}
				}
				av_packet_free(&packet);
			}

			/*
			 * Woken without a packet (the timed pop expired):
			 * run the periodic checks below anyway so live
			 * audio staleness and the sync report keep their
			 * cadence.
			 */
			if (isLiveAudioStale(
				    liveInput, audioActive, audioSeen,
				    std::chrono::duration_cast<std::chrono::milliseconds>(
					    std::chrono::steady_clock::now() - lastAudioPacketAt)
						.count())) {
				qWarning() << "FFmpeg backend: live audio packets stopped, continuing video-only";
				m_audio.close(false);
				audioActive = false;
				audioSilenceFallback = true;
				m_audioClockPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
			}
			/* Periodic A/V clock report for live sync measurements. */
			if (audioActive && !m_cancelRequested.load(std::memory_order_acquire)) {
				const auto now = std::chrono::steady_clock::now();
				if (now - m_lastSyncLog >= std::chrono::seconds(5)) {
					const double reportSecs =
					    std::chrono::duration<double>(now - m_lastSyncLog).count();
					m_lastSyncLog = now;
					/* ffplay-style A/V offset: one snapshot of every clock,
					 * all in absolute stream time, audio master corrected
					 * by the sink buffer delay.  Invalid anchors report no
					 * offset instead of a misleading zero. */
					const qint64 videoPtsUs =
					    m_displayedVideoPtsUs.load(
						    std::memory_order_relaxed);
					const qint64 videoPosUs =
					    videoPtsUs == AV_NOPTS_VALUE ||
						    firstPtsUs.load(std::memory_order_acquire) == AV_NOPTS_VALUE
						? AV_NOPTS_VALUE
						: videoPtsUs - firstPtsUs;
					const qint64 audioPosUs = m_audio.positionUs();
					const qint64 anchorUs = m_audio.anchorPtsUs();
					const qint64 audioAbsUs =
					    anchorUs == AV_NOPTS_VALUE
						? AV_NOPTS_VALUE
						: anchorUs + audioPosUs;
					const bool offsetValid =
					    videoPtsUs != AV_NOPTS_VALUE &&
					    audioAbsUs != AV_NOPTS_VALUE;
					const qint64 lastDecodedPtsUs =
					    m_lastDecodedVideoPtsUs.load(
						    std::memory_order_relaxed);
					const quint64 queueDrops =
					    m_frameQueueDrops.load(std::memory_order_relaxed);
					std::size_t queueDepth = 0;
					qint64 oldestQueuedPtsUs = AV_NOPTS_VALUE;
					qint64 newestQueuedPtsUs = AV_NOPTS_VALUE;
					{
						std::lock_guard<std::mutex> lock(m_frameMutex);
						queueDepth = m_frames.size();
						if (!m_frames.empty()) {
							oldestQueuedPtsUs = m_frames.front().ptsUs;
							newestQueuedPtsUs = m_frames.back().ptsUs;
						}
					}
					qInfo() << "FFmpeg backend: A/V sync - video"
					       << (videoPosUs == AV_NOPTS_VALUE
						   ? QStringLiteral("n/a")
						   : QString::number(videoPosUs / 1000))
					       << "ms, audio" << audioPosUs / 1000
					       << "ms, offset"
					       << (offsetValid
						  ? QString::number(
							 (videoPtsUs - audioAbsUs) / 1000)
							 + QStringLiteral("ms")
						  : QStringLiteral("n/a"))
					       << ", displayed PTS" << videoPtsUs << "us, audio anchor"
					       << anchorUs << "us, decoded PTS" << lastDecodedPtsUs
					       << "us, queued" << queueDepth << "frames ["
					       << oldestQueuedPtsUs << "," << newestQueuedPtsUs
					       << "us], queue drops" << queueDrops;

					/*
					 * BT.1359-1 quality for the report window: the
					 * share of presented frames whose video/audio
					 * offset stays inside the detectability and
					 * acceptability windows, the share of decoded
					 * frames dropped instead of presented, and the
					 * presentation rate actually achieved.
					 */
					qint64 qualityDisplayed = 0;
					qint64 qualityDetect = 0;
					qint64 qualityAccept = 0;
					quint64 droppedDelta = 0;
					{
						std::lock_guard<std::mutex> lock(m_frameMutex);
						const quint64 dropsNow =
						    m_frameQueueDrops.load(std::memory_order_relaxed);
						droppedDelta = dropsNow - m_qualityDropsBase;
						m_qualityDropsBase = dropsNow;
						qualityDisplayed = m_qualityDisplayed;
						qualityDetect = m_qualityInSyncDetect;
						qualityAccept = m_qualityInSyncAccept;
						m_qualityDisplayed = 0;
						m_qualityInSyncDetect = 0;
						m_qualityInSyncAccept = 0;
					}
					const auto percent = [](qint64 numerator, qint64 denominator) {
						if (denominator <= 0)
							return QStringLiteral("n/a");
						return QString::number(100.0 * numerator / denominator, 'f', 1)
						       + QStringLiteral("%");
					};
					/*
					 * Dropped frames belong to the denominator as well: they
					 * were never presented, so they count against the in-sync
					 * percentages instead of staying invisible next to a
					 * 100 % report.
					 */
					const qint64 qualityTotal =
					    qualityDisplayed +
					    static_cast<qint64>(droppedDelta);
					qInfo() << QStringLiteral(
						"FFmpeg backend: BT.1359-1 A/V sync quality (last 5 s): "
						"detectability: %1, acceptability: %2, "
						"frames dropped %3, displayed %4 fps")
						.arg(percent(qualityDetect, qualityTotal))
						.arg(percent(qualityAccept, qualityTotal))
						.arg(percent(static_cast<qint64>(droppedDelta),
							     qualityTotal))
						.arg(qualityDisplayed /
							    (reportSecs > 0 ? reportSecs : 1.0),
						      0, 'f', 1);
				}
			}
		}
		/*
		 * On a clean end of stream flush the decoder so the frames
		 * it still holds get out; cancel and errors skip the
		 * flush.
		 */
		if (audioActive && audioCodecContext &&
		    endOfStream.load(std::memory_order_acquire) &&
		    !failed.load(std::memory_order_acquire) &&
		    !m_cancelRequested.load(std::memory_order_acquire)) {
			avcodec_send_packet(audioCodecContext, nullptr);
			while (!m_cancelRequested.load(std::memory_order_acquire) &&
			       avcodec_receive_frame(audioCodecContext, audioFrame) == 0) {
				writeAudio(audioFrame);
				av_frame_unref(audioFrame);
			}
		}
	};

	auto subtitleWorker = [&]() {
		quint64 lastGeneration = m_decodeGeneration.load(std::memory_order_acquire);
		/* Last page handed to the viewer, to skip re-emissions while the
		 * broadcast keeps repeating the same page. */
		QImage lastTeletextPage;
		while (true) {
			AVPacket *packet = m_subtitleQueue.pop();
			if (!packet)
				break;
			if (m_cancelRequested.load(std::memory_order_acquire)) {
				av_packet_free(&packet);
				break;
			}
			const quint64 generation = m_decodeGeneration.load(std::memory_order_acquire);
			if (generation != lastGeneration) {
				lastGeneration = generation;
				/*
				 * A seek moved the timeline: flush the
				 * subtitle decoders and drop the cues
				 * decoded so far.
				 */
				for (auto &decoder : subtitleDecoders)
					avcodec_flush_buffers(decoder.second);
				{
					std::lock_guard<std::mutex> lock(m_subtitleMutex);
					m_subtitleCues.clear();
					m_pendingDvbClear.clear();
				}
				av_packet_free(&packet);
				continue;
			}
			const int subtitleTrack = [&] {
				for (size_t i = 0; i < subtitleDecoders.size(); ++i) {
					if (subtitleDecoders[i].first == packet->stream_index)
						return static_cast<int>(i);
				}
				return -1;
			}();
			if (subtitleTrack >= 0) {
				++subtitlePacketCounts[subtitleTrack];
				AVSubtitle subtitle{};
				int gotSubtitle = 0;
				AVCodecContext *context = subtitleDecoders[subtitleTrack].second;
				const int subtitleResult = avcodec_decode_subtitle2(
					context, &subtitle, &gotSubtitle, packet);
				if (subtitleResult >= 0 && gotSubtitle) {
					++subtitleDecodedCounts[subtitleTrack];
					subtitleRectCounts[subtitleTrack] += subtitle.num_rects;
					AVStream *stream = format->streams[packet->stream_index];
					qint64 packetPtsUs = AV_NOPTS_VALUE;
					if (packet->pts != AV_NOPTS_VALUE)
						packetPtsUs = av_rescale_q(packet->pts, stream->time_base,
									      AV_TIME_BASE_Q);
					else if (subtitle.pts != AV_NOPTS_VALUE)
						packetPtsUs = subtitle.pts;
					/*
					 * live DVB stream starts with an absolute PTS, but subtitles
					 * are relative to the playback timeline.
					 */
					const qint64 firstUs = firstPtsUs.load(std::memory_order_relaxed);
					if (packetPtsUs != AV_NOPTS_VALUE) {
						if (firstUs == AV_NOPTS_VALUE)
							packetPtsUs = AV_NOPTS_VALUE;
						else
							packetPtsUs -= firstUs;
					}
					if (packetPtsUs != AV_NOPTS_VALUE)
						++subtitleTimestampCounts[subtitleTrack];
					QVector<SubtitleCue> cues;
					if (packetPtsUs != AV_NOPTS_VALUE) {
						const int codecId =
						    format->streams[packet->stream_index]->codecpar->codec_id;
						const bool isDvbSubtitle = codecId == AV_CODEC_ID_DVB_SUBTITLE;
						if (isDvbSubtitle) {
							/*
							 * One decoded event already carries the whole page:
							 * FFmpeg re-emits every region the object segments
							 * painted, so do not draw the previous page underneath
							 * it - regions that a new composition dropped must
							 * disappear with it, not linger as stale lines.
							 */
							const int maxDisplaySec =
							    Configuration::instance()->getSubtitleMaxDisplaySec();
							const qint64 pageEndUs = maxDisplaySec > 0 ?
							    packetPtsUs + static_cast<qint64>(maxDisplaySec) * 1000000 :
							    std::numeric_limits<qint64>::max();
							QHash<QRect, QImage> renderedRegions;
							for (unsigned int i = 0; i < subtitle.num_rects; ++i) {
								const AVSubtitleRect *rect = subtitle.rects[i];
								if (rect->type != SUBTITLE_BITMAP)
									continue;
								QImage image = renderBitmapSubtitle(*rect);
								if (!image.isNull())
									renderedRegions.insert(QRect(rect->x, rect->y,
										     rect->w, rect->h),
									     std::move(image));
								}
							if (subtitle.num_rects == 0) {
								/*
								 * A regionless composition marks the page gone.
								 * Broadcasters emit one right before the replacement page on every
								 * caption update, so blanking for that burst would strobe the
								 * screen.  Hold the clear back instead: a replacement within
								 * kDvbClearGraceUs cancels it, and a blank interval that stands
								 * alone is still shown, starting at most that late.
								 */
								std::lock_guard<std::mutex> lock(m_subtitleMutex);
								m_pendingDvbClear[subtitleTrack].append(packetPtsUs);
								avsubtitle_free(&subtitle);
								continue;
							}
							std::lock_guard<std::mutex> lock(m_subtitleMutex);
							/*
							 * Pages are timed entries, not one overwritable slot: a
							 * page decoded ahead of playback must not erase the page
							 * that is currently visible.  Drop entries that can no
							 * longer be visible at this packet's time, bound the
							 * per-track history, then append this page so
							 * subtitlesAt() can pick the latest one that has started.
							 */
							m_subtitleCues.erase(
							std::remove_if(m_subtitleCues.begin(), m_subtitleCues.end(),
								[subtitleTrack, packetPtsUs](const SubtitleCue &cue) {
									return cue.trackIndex == subtitleTrack &&
									cue.isDvbSnapshot &&
									cue.endUs < packetPtsUs;
								}), m_subtitleCues.end());
							constexpr int kMaxDvbPagesPerTrack = 8;
							int pageCount = 0;
							auto oldest = m_subtitleCues.cend();
							for (auto it = m_subtitleCues.cbegin(); it != m_subtitleCues.cend(); ++it) {
								if (it->trackIndex == subtitleTrack && it->isDvbSnapshot) {
									++pageCount;
									if (oldest == m_subtitleCues.cend() ||
									    it->startUs < oldest->startUs)
										oldest = it;
								}
							}
							if (pageCount >= kMaxDvbPagesPerTrack &&
							    oldest != m_subtitleCues.cend())
								m_subtitleCues.erase(oldest);
							int width = std::max(1, m_videoWidth.load(std::memory_order_relaxed));
							int height = std::max(1, m_videoHeight.load(std::memory_order_relaxed));
							for (auto it = renderedRegions.cbegin();
							     it != renderedRegions.cend(); ++it) {
								width = std::max(width, it.key().right() + 1);
								height = std::max(height, it.key().bottom() + 1);
							}
							width = std::clamp(width, 1, 7680);
							height = std::clamp(height, 1, 4320);
							QImage page(width, height, QImage::Format_ARGB32_Premultiplied);
							page.fill(Qt::transparent);
							QPainter painter(&page);
							painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
							for (auto it = renderedRegions.cbegin();
							     it != renderedRegions.cend(); ++it)
								painter.drawImage(it.key(), it.value());
							painter.end();
							const quint64 contentHash = qChecksum(QByteArrayView(
							    reinterpret_cast<const char *>(page.bits()),
							    page.bytesPerLine() * page.height()));
							/*
							 * An empty composition is a real page: it clears the
							 * previous one.  Only queue a new empty page when the
							 * current entry is not already an identical empty page.
							 */
							bool appendPage = true;
							if (subtitle.num_rects > 0 && renderedRegions.isEmpty())
								/* Nothing renderable: keep the current page. */
								appendPage = false;
							if (appendPage) {
								m_subtitleCues.append({std::move(page), QRect(0, 0, width, height),
										      packetPtsUs, pageEndUs, subtitleTrack,
										      contentHash, true});
							}
							avsubtitle_free(&subtitle);
							continue;
						}
						const qint64 startUs = packetPtsUs +
							static_cast<qint64>(subtitle.start_display_time) * 1000;
						qint64 endUs = packetPtsUs +
							static_cast<qint64>(subtitle.end_display_time) * 1000;
						const int subtitleMaxDisplaySec =
						    Configuration::instance()->getSubtitleMaxDisplaySec();
						if (subtitleMaxDisplaySec > 0) {
							const qint64 maxDisplayUs =
							    static_cast<qint64>(subtitleMaxDisplaySec) * 1000000;
							if (endUs > startUs + maxDisplayUs)
								endUs = startUs + maxDisplayUs;
						}
						if (endUs <= startUs)
							endUs = startUs + 5000000;
						for (unsigned int i = 0; i < subtitle.num_rects; ++i) {
							const AVSubtitleRect *rect = subtitle.rects[i];
							if (rect->type == SUBTITLE_BITMAP) {
								QImage image = renderBitmapSubtitle(*rect);
								if (image.isNull())
									continue;
								const int codecId =
								    format->streams[packet->stream_index]->codecpar->codec_id;
								if (codecId == AV_CODEC_ID_DVB_TELETEXT) {
								/*
								 * Teletext pages belong to the viewer, not to the
								 * subtitle overlay: the transmitter sweeps the whole
								 * magazine far faster than a person reads it, so
								 * handing every page to the overlay would run the
								 * pages through the picture.
								 */
									if (image != lastTeletextPage) {
										lastTeletextPage = image;
										emit teletextPageAvailable(image);
									}
									continue;
								}
								const quint64 contentHash =
								    qChecksum(QByteArrayView(reinterpret_cast<const char *>(
									image.bits()), image.bytesPerLine() * image.height()));
								cues.append({std::move(image), QRect(rect->x, rect->y,
													  rect->w, rect->h),
										     startUs, endUs, subtitleTrack, contentHash});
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
								const quint64 contentHash =
								    qChecksum(QByteArrayView(reinterpret_cast<const char *>(
									image.bits()), image.bytesPerLine() * image.height()));
								cues.append({std::move(image),
									     QRect(0, 0, canvasWidth, canvasHeight),
									     startUs, endUs, subtitleTrack, contentHash});
							}
						}
						if (!cues.isEmpty()) {
							++subtitleCueCounts[subtitleTrack];
							if (!firstCueLogged) {
								firstCueLogged = true;
								qInfo() << "FFmpeg backend: decoded first subtitle cue ("
								       << cues.size() << "rect(s), track" << subtitleTrack
								       << ") for" << m_path;
							}
							std::lock_guard<std::mutex> lock(m_subtitleMutex);
							if (cues.first().isDvbSnapshot) {
								m_subtitleCues.erase(
									std::remove_if(m_subtitleCues.begin(), m_subtitleCues.end(),
									       [subtitleTrack](const SubtitleCue &cue) {
										       return cue.trackIndex == subtitleTrack &&
										      !cue.isDvbSnapshot;
								       }), m_subtitleCues.end());
							} else {
								qint64 liveMaxStart = AV_NOPTS_VALUE;
								for (const SubtitleCue &old : m_subtitleCues) {
									if (old.trackIndex == subtitleTrack && !old.isDvbSnapshot &&
									    old.endUs > packetPtsUs &&
									    (liveMaxStart == AV_NOPTS_VALUE ||
									     old.startUs > liveMaxStart))
										liveMaxStart = old.startUs;
								}
								const bool staleReSend = liveMaxStart != AV_NOPTS_VALUE &&
									cues.first().startUs < liveMaxStart;
								if (!staleReSend)
									for (const SubtitleCue &cue : cues)
										m_subtitleCues.append(cue);
							}

							/*
							 * Bound the list per track so a high-rate track (some streams
							 * send a new subtitle page many times per second) cannot
							 * push another track's live cues out when the memory cap
							 * kicks in.
							 */
							constexpr int kMaxCuesPerTrack = 32;
							QHash<int, int> cueCounts;
							for (const SubtitleCue &cue : m_subtitleCues)
								++cueCounts[cue.trackIndex];
							for (auto it = m_subtitleCues.begin(); it != m_subtitleCues.end();) {
								const int track = it->trackIndex;
								if (cueCounts[track] > kMaxCuesPerTrack) {
									it = m_subtitleCues.erase(it);
									--cueCounts[track];
								} else {
									++it;
								}
							}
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
			av_packet_free(&packet);

			/* Periodic subtitle decode telemetry for live service verification. */
			const auto subtitleReportNow = std::chrono::steady_clock::now();
			if (subtitleReportNow - lastSubtitleReport >= std::chrono::seconds(10)) {
				lastSubtitleReport = subtitleReportNow;
				for (size_t i = 0; i < subtitleDecoders.size(); ++i) {
					qInfo() << "FFmpeg backend: subtitle track"
						   << subtitleNames[static_cast<int>(i)]
						   << "packets" << subtitlePacketCounts[i]
						   << "received" << (subtitlePacketCounts[i] - lastPacketReport[i])
						   << "decoded" << subtitleDecodedCounts[i]
						   << "rects" << subtitleRectCounts[i]
						   << "timestamped" << subtitleTimestampCounts[i]
						   << "renderable cues" << subtitleCueCounts[i];
				}
				lastPacketReport = subtitlePacketCounts;
			}
		}
	};

	m_videoThread = std::thread(videoWorker);
	m_audioThread = std::thread(audioWorker);
	m_subtitleThread = std::thread(subtitleWorker);

	while (!m_cancelRequested.load(std::memory_order_acquire) &&
	       !endOfStream.load(std::memory_order_acquire) &&
	       !failed.load(std::memory_order_acquire)) {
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
				/*
				 * The workers flush their decoders and drop
				 * their queued packets when the generation
				 * changes; the seek target feeds the video
				 * worker's timeline.
				 */
				m_seekTargetMs.store(seekMs, std::memory_order_relaxed);
				m_decodeGeneration.fetch_add(1, std::memory_order_release);
				m_videoQueue.reset();
				m_audioQueue.reset();
				m_subtitleQueue.reset();
				{
					std::lock_guard<std::mutex> lock(m_frameMutex);
					m_frames.clear();
					m_queuedFrameBytes = 0;
					m_notificationPending = false;
				}
				m_currentTimeMs.store(seekMs, std::memory_order_relaxed);
				m_audioClockPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
				m_lastDecodedVideoPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
				m_displayedVideoPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
			}
			emit seekCompleted(m_generation, seekMs, seekSucceeded);
		}

		/*
		 * Do not read ahead of the video worker: once the video queue
		 * fills up this thread would block in push() and the audio
		 * worker would starve of packets.  Waiting here keeps every
		 * queue shallow.  Live sources never wait: the source is a FIFO
		 * and backing it up loses transport-stream packets.
		 */
		while (!liveInput &&
		       !m_cancelRequested.load(std::memory_order_acquire) &&
		       !endOfStream.load(std::memory_order_acquire) &&
		       !failed.load(std::memory_order_acquire) &&
		       m_seekRequestMs.load(std::memory_order_relaxed) < 0 &&
		       m_videoQueue.size() >= kVideoQueueHighWater)
			std::this_thread::sleep_for(std::chrono::milliseconds(2));

		const int ret = m_input.readPacket(packet);
		if (ret == AVERROR_EOF) {
			endOfStream.store(true, std::memory_order_release);
			break;
		}
		if (ret < 0) {
			if (ret == AVERROR_EXIT ||
			    m_cancelRequested.load(std::memory_order_acquire))
				break;
			qWarning() << "FFmpeg backend: read failure on" << m_path;
			failed.store(true, std::memory_order_release);
			break;
		}

		/*
		 * Route the packet to the worker that owns its stream.  A
		 * copy is queued because `packet` is reused by the next
		 * read; a stopped queue ends the session.
		 */
		bool queueStopped = false;
		const int streamIndex = packet->stream_index;
		if (streamIndex >= 0 &&
		    streamIndex < static_cast<int>(format->nb_streams)) {
			const int codecType = format->streams[streamIndex]->codecpar->codec_type;
			PacketQueue *queue = nullptr;
			if (codecType == AVMEDIA_TYPE_VIDEO &&
			    streamIndex == videoIndex)
				queue = &m_videoQueue;
			else if (codecType == AVMEDIA_TYPE_AUDIO)
				queue = &m_audioQueue;
			else if (codecType == AVMEDIA_TYPE_SUBTITLE)
				queue = &m_subtitleQueue;
			if (queue) {
				AVPacket *queued = av_packet_alloc();
				if (queued && av_packet_ref(queued, packet) >= 0) {
					if (!queue->push(queued, liveInput)) {
						av_packet_free(&queued);
						queueStopped = true;
					}
				} else {
					av_packet_free(&queued);
				}
			}
		}
		av_packet_unref(packet);
		if (queueStopped)
			break;
	}

	/*
	 * The demultiplexer is done: close the queues so the workers drain
	 * and flush their decoders, then wait for them before releasing
	 * the shared decoder state.
	 */
	m_videoQueue.close();
	m_audioQueue.close();
	m_subtitleQueue.close();
	if (m_videoThread.joinable())
		m_videoThread.join();
	if (m_audioThread.joinable())
		m_audioThread.join();
	if (m_subtitleThread.joinable())
		m_subtitleThread.join();

	for (size_t i = 0; i < subtitleDecoders.size(); ++i) {
		qInfo() << "FFmpeg backend: subtitle track" << subtitleNames[static_cast<int>(i)]
			   << "packets" << subtitlePacketCounts[i]
			   << "decoded" << subtitleDecodedCounts[i]
			   << "rects" << subtitleRectCounts[i]
			   << "timestamped" << subtitleTimestampCounts[i]
			   << "renderable cues" << subtitleCueCounts[i];
	}

	m_audio.close();
	av_frame_free(&audioFrame);
	avcodec_free_context(&audioCodecContext);
	avcodec_free_context(&candidateAudioCodecContext);
	av_frame_free(&frame);
	av_packet_free(&packet);
	avfilter_graph_free(&deinterlaceGraph);
	sws_freeContext(swscaleContext);
	avcodec_free_context(&codecContext);
	freeSubtitleDecoders();

	const int finishStatus = m_cancelRequested.load(std::memory_order_acquire)
				     ? Cancelled
				     : (endOfStream.load(std::memory_order_acquire) && !failed.load(std::memory_order_acquire) ? EndOfStream : Error);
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

QMap<QString, QString> FfmpegPlayback::metadata() const
{
	std::lock_guard<std::mutex> lock(m_metadataMutex);
	return m_metadata;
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

/*
 * Hold regionless DVB compositions back by this grace period: a
 * replacement page arriving within the window cancels the clear
 * (repaint bursts around caption updates on live streams), while a
 * blank interval that stands alone is still shown - it just starts
 * at most that late.
 */
constexpr qint64 kDvbClearGraceUs = 800000;

QVector<FfmpegPlayback::SubtitleCue>
FfmpegPlayback::subtitlesAt(qint64 ptsUs) const
{
	{
		// Temporary test scaffolding (test commit only): 200 ms file watcher so
		// headless capture tests can switch tracks deterministically;
		// "off" deselects, unknown names fall back to none.
		static QElapsedTimer switchTimer;
		static QString lastSwitch;
		if (!switchTimer.isValid() || switchTimer.elapsed() >= 200) {
			switchTimer.restart();
			QFile switchFile(QStringLiteral("/tmp/kaff-switch-test"));
			if (switchFile.open(QIODevice::ReadOnly | QIODevice::Text)) {
				const QString want = QString::fromUtf8(switchFile.readAll()).trimmed();
				switchFile.close();
				if (!want.isEmpty() && want != lastSwitch) {
					lastSwitch = want;
					const int idx = want == QLatin1String("off") ? -1 :
						      m_subtitleNames.indexOf(want);
					const_cast<FfmpegPlayback *>(this)->setCurrentSubtitle(idx);
				}
			}
		}
	}
	const int selected = m_selectedSubtitle.load(std::memory_order_relaxed);
	QVector<SubtitleCue> active;
	if (selected < 0 || ptsUs == AV_NOPTS_VALUE)
		return active;

	std::lock_guard<std::mutex> lock(m_subtitleMutex);
	/*
	 * Materialize a held-back clear once its grace window passed
	 * without a replacement page: the blank interval is then shown
	 * from its composition time on.
	 */
	auto *self = const_cast<FfmpegPlayback *>(this);
	while (true) {
		const auto pendings = self->m_pendingDvbClear.constFind(selected);
		if (pendings == self->m_pendingDvbClear.cend() || pendings->isEmpty() ||
		    ptsUs < pendings->first() + kDvbClearGraceUs)
			break;
		const qint64 startUs = pendings->first();
		self->m_pendingDvbClear[selected].removeFirst();
		/*
		 * A page composed within the grace window after the clear means
		 * the clear was a repaint, not a blank interval: keep the previous
		 * page visible instead of blanking.
		 */
		if (std::any_of(m_subtitleCues.cbegin(), m_subtitleCues.cend(),
				[&](const SubtitleCue &cue) {
					return cue.isDvbSnapshot && cue.trackIndex == selected &&
					    cue.startUs > startUs &&
					    cue.startUs <= startUs + kDvbClearGraceUs;
				}))
			continue;
		const int maxDisplaySec =
		    Configuration::instance()->getSubtitleMaxDisplaySec();
		const qint64 pageEndUs = maxDisplaySec > 0 ?
		    startUs + static_cast<qint64>(maxDisplaySec) * 1000000 :
		    std::numeric_limits<qint64>::max();
		const int width = std::clamp(
		    std::max(1, m_videoWidth.load(std::memory_order_relaxed)), 1, 7680);
		const int height = std::clamp(
		    std::max(1, m_videoHeight.load(std::memory_order_relaxed)), 1, 4320);
		QImage page(width, height, QImage::Format_ARGB32_Premultiplied);
		page.fill(Qt::transparent);
		const quint64 contentHash = qChecksum(QByteArrayView(
		    reinterpret_cast<const char *>(page.bits()),
		    page.bytesPerLine() * page.height()));
		self->m_subtitleCues.append({std::move(page), QRect(0, 0, width, height),
					      startUs, pageEndUs, selected, contentHash,
					      true});
	}
	int bestDvbIndex = -1;
	for (qsizetype i = 0; i < m_subtitleCues.size(); ++i) {
		const SubtitleCue &cue = m_subtitleCues.at(i);
		if (cue.trackIndex != selected ||
		    !isSubtitleCueVisible(ptsUs, cue.startUs, cue.endUs))
			continue;
		if (cue.isDvbSnapshot) {
			/*
			 * One current page per track: the latest page that
			 * has started wins, so a page decoded ahead of
			 * playback cannot replace the visible one early.
			 */
			if (bestDvbIndex < 0 ||
			    cue.startUs >= m_subtitleCues.at(bestDvbIndex).startUs)
				bestDvbIndex = static_cast<int>(i);
		} else {
			active.append(cue);
		}
	}
	if (bestDvbIndex >= 0)
		active.append(m_subtitleCues.at(bestDvbIndex));
	return active;
}

void FfmpegPlayback::setDeinterlacing(int mode)
{
	m_deinterlaceMode.store(mode, std::memory_order_relaxed);
}

void FfmpegPlayback::setCurrentSubtitle(int index)
{
	// Selection only filters presentation.  Cues of the selected track that
	// are still within their display window stay queued, so switching back
	// shows that track's current page instead of a blank gap.  Expired cues
	// cannot resurface: subtitlesAt() filters by visibility and the packet
	// path drops cues whose window has ended.
	m_selectedSubtitle.exchange(index, std::memory_order_relaxed);
}

struct SrtCue {
	qint64 startMs;
	qint64 endMs;
	QString text;
};

static bool parseSrtTimestamp(const QString &field, qint64 *msOut)
{
	QString time = field;
	int fractionMs = 0;
	const int separator =
	    qMax(time.lastIndexOf(u','), time.lastIndexOf(u'.'));
	if (separator >= 0) {
		QString fraction = time.mid(separator + 1);
		while (fraction.size() < 3)
			fraction += u'0';
		bool ok = false;
		fractionMs = fraction.left(3).toInt(&ok);
		if (!ok)
			return false;
		time = time.left(separator);
	}
	const QStringList parts = time.split(u':');
	qint64 hours = 0;
	qint64 minutes = 0;
	qint64 seconds = 0;
	if (parts.size() == 3) {
		hours = parts.at(0).toLongLong();
		minutes = parts.at(1).toLongLong();
		seconds = parts.at(2).toLongLong();
	} else if (parts.size() == 2) {
		minutes = parts.at(0).toLongLong();
		seconds = parts.at(1).toLongLong();
	} else {
		return false;
	}
	*msOut = hours * 3600000 + minutes * 60000 + seconds * 1000 +
		 fractionMs;
	return true;
}

static QVector<SrtCue> parseSrtData(const QByteArray &data)
{
	QByteArray bytes = data;
	if (bytes.startsWith("\xEF\xBB\xBF"))
		bytes.remove(0, 3);
	QString text = QString::fromUtf8(bytes);
	if (text.contains(QChar(0xFFFD)))
		text = QString::fromLatin1(bytes);

	QVector<SrtCue> cues;
	const QStringList lines = text.split(u'\n');
	for (int i = 0; i < lines.size(); ++i) {
		const QString line = lines.at(i).trimmed();
		const int arrow = line.indexOf("-->");
		if (arrow < 0)
			continue;
		qint64 startMs = 0;
		qint64 endMs = 0;
		if (!parseSrtTimestamp(line.left(arrow).trimmed(), &startMs) ||
		    !parseSrtTimestamp(line.mid(arrow + 3).trimmed(), &endMs))
			continue;
		QString cueText;
		int j = i + 1;
		while (j < lines.size()) {
			const QString next = lines.at(j).trimmed();
			if (next.isEmpty())
				break;
			if (!cueText.isEmpty())
				cueText += u'\n';
			cueText += next;
			++j;
		}
		if (cueText.isEmpty())
			continue;
		if (endMs <= startMs)
			endMs = startMs + 5000;
		cues.append({startMs, endMs, cueText});
		i = j - 1;
	}
	return cues;
}

bool FfmpegPlayback::addExternalSubtitle(const QUrl &url)
{
	const QString path = url.toLocalFile();
	QFile file(path);
	if (path.isEmpty() || !file.open(QIODevice::ReadOnly)) {
		qWarning() << "FFmpeg backend: cannot open external subtitle file"
			   << path;
		return false;
	}
	const QVector<SrtCue> srtCues = parseSrtData(file.readAll());
	if (srtCues.isEmpty()) {
		qWarning() << "FFmpeg backend: no subtitle cues found in" << path;
		return false;
	}

	const qint64 anchorUs = currentTimeMs() * 1000;
	const int videoWidth = m_videoWidth.load(std::memory_order_relaxed);
	const int videoHeight = m_videoHeight.load(std::memory_order_relaxed);
	const int refWidth = videoWidth > 0 ? videoWidth : 1280;
	const int refHeight = videoHeight > 0 ? videoHeight : 720;
	const int margin = qMax(8, refHeight * 3 / 100);

	QVector<SubtitleCue> cues;
	for (const SrtCue &srt : srtCues) {
		const QImage image = renderSubtitleCueText(srt.text);
		if (image.isNull())
			continue;
		const int x = qMax(0, (refWidth - image.width()) / 2);
		const int y = qMax(0, refHeight - image.height() - margin);
		const quint64 contentHash = qChecksum(QByteArrayView(
		     reinterpret_cast<const char *>(image.bits()),
		     image.bytesPerLine() * image.height()));
		cues.append({image, QRect(x, y, image.width(), image.height()),
			     anchorUs + srt.startMs * 1000,
			     anchorUs + srt.endMs * 1000, -1, contentHash});
	}
	if (cues.isEmpty()) {
		qWarning() << "FFmpeg backend: no renderable subtitle cues in"
			   << path;
		return false;
	}

	{
		std::lock_guard<std::mutex> lock(m_subtitleMutex);
		const int trackIndex = m_subtitleNames.size();
		for (SubtitleCue &cue : cues)
			cue.trackIndex = trackIndex;
		m_subtitleCues.append(cues);
		m_subtitleNames.append(QStringLiteral("External: ") +
				       url.fileName());
	}
	emit subtitlesChanged(m_generation);
	return true;
}

QImage FfmpegPlayback::renderSubtitleCueText(const QString &text) const
{
	const int videoWidth = m_videoWidth.load(std::memory_order_relaxed);
	const int videoHeight = m_videoHeight.load(std::memory_order_relaxed);
	const int refWidth = videoWidth > 0 ? videoWidth : 1280;
	const int refHeight = videoHeight > 0 ? videoHeight : 720;
	const int pixelSize = qMax(14, refHeight / 25);

	QFont font;
	font.setPixelSize(pixelSize);
	QFontMetrics metrics(font);
	const int maxWidth = refWidth * 9 / 10;

	const QStringList words = text.split(u' ', Qt::SkipEmptyParts);
	QStringList lines;
	QString current;
	for (const QString &word : words) {
		const QString candidate =
		    current.isEmpty() ? word : current + u' ' + word;
		if (!current.isEmpty() &&
		    metrics.horizontalAdvance(candidate) > maxWidth) {
			lines.append(current);
			current = word;
		} else {
			current = candidate;
		}
	}
	if (!current.isEmpty())
		lines.append(current);
	if (lines.isEmpty())
		return QImage();

	const int lineHeight = metrics.height();
	const int margin = pixelSize / 2;
	int textWidth = 0;
	for (const QString &line : lines)
		textWidth = qMax(textWidth, metrics.horizontalAdvance(line));

	QImage image(textWidth + margin * 2,
		     lineHeight * lines.size() + margin * 2,
		     QImage::Format_ARGB32_Premultiplied);
	image.fill(Qt::transparent);

	QPainter painter(&image);
	painter.setFont(font);
	const int originX = margin;
	const int originY = margin + metrics.ascent();
	auto drawLines = [&painter, &lines, originX, originY, lineHeight](
			const QColor &color, int offsetX, int offsetY) {
		painter.setPen(color);
		int y = originY + offsetY;
		for (const QString &line : lines) {
			painter.drawText(originX + offsetX, y, line);
			y += lineHeight;
		}
	};
	for (int dx = -2; dx <= 2; ++dx) {
		for (int dy = -2; dy <= 2; ++dy) {
			if (dx == 0 && dy == 0)
				continue;
			drawLines(Qt::black, dx, dy);
		}
	}
	drawLines(Qt::white, 0, 0);
	painter.end();
	return image;
}

QStringList FfmpegPlayback::audioStreamNames() const
{
	std::lock_guard<std::mutex> lock(m_audioStreamsMutex);
	return m_audioStreamNames;
}

void FfmpegPlayback::setAudioStream(int streamIndex)
{
	std::lock_guard<std::mutex> lock(m_audioStreamsMutex);
	if (streamIndex < 0 || streamIndex >= m_audioStreamNames.size())
		return;
	m_requestedAudioStream.store(m_audioStreamIndexes.at(streamIndex),
				    std::memory_order_release);
}

void FfmpegPlayback::setAudioDevice(const QString &device)
{
	std::lock_guard<std::mutex> lock(m_audioSettingsMutex);
	m_audioDevice = device.isEmpty() ? QStringLiteral("default") : device;
}

void FfmpegPlayback::setVolume(int volume)
{
	m_audio.setVolume(volume);
}

void FfmpegPlayback::setPaused(bool paused)
{
	m_paused.store(paused, std::memory_order_release);
}

void FfmpegPlayback::setMuted(bool muted)
{
	m_audio.setMuted(muted);
}
