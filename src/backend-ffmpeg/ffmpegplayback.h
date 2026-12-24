/*
 * ffmpegplayback.h - one playback session of the FFmpeg backend.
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

#ifndef FFMPEGPLAYBACK_H
#define FFMPEGPLAYBACK_H

#include "ffmpeginput.h"
#include "ffmpegaudio.h"

#include <QHash>
#include <QImage>
#include <QMap>
#include <QObject>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QList>
#include <QVector>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

struct AVSubtitleRect;
struct AVPacket;

/*
 * A bounded queue of owned AVPacket pointers.  The demultiplexer thread
 * pushes decoded packets and the per-stream worker threads pop them, so
 * demuxing, video decoding, audio decoding and subtitle decoding run on
 * separate threads.  push()/pop() block on the queue's condition
 * variables; close() tells the workers the producer is done and stop()
 * tears the queue down when a session is cancelled.
 */
class PacketQueue
{
public:
	explicit PacketQueue(std::size_t maxPackets)
		: m_maxPackets(maxPackets)
	{
	}
	PacketQueue(const PacketQueue &) = delete;
	PacketQueue &operator=(const PacketQueue &) = delete;

	/* Takes ownership of `packet` on success.  Blocks while full and
	 * returns false once the queue was stopped, leaving `packet` to the
	 * caller. */
	bool push(AVPacket *packet);
	/* Like push() but, when the queue is full and `dropOldest` is set,
	 * drops the oldest packet first instead of blocking.  Live sources
	 * use this so the demultiplexer never blocks on a slow worker. */
	bool push(AVPacket *packet, bool dropOldest);
	/* Blocks until an owned packet is available; returns nullptr once
	 * the queue is stopped, or the producer is done and drained. */
	AVPacket *pop();
	enum class PopResult {
		Packet,   /* an owned packet is available in `packet` */
		Timeout,  /* nothing arrived within the timeout */
		Finished  /* stopped, or the producer is done and drained */
	};
	/* Like pop() but gives up after `timeout` so a worker can do
	 * periodic work (e.g. the live-audio staleness check) even while no
	 * packets arrive. */
	PopResult pop(AVPacket *&packet, std::chrono::milliseconds timeout);
	/* The producer will push no more packets. */
	void close();
	/* Immediate teardown for cancellation; frees any queued packets. */
	void stop();
	/* Drops every packet and reopens the queue for a new session. */
	void reset();
	bool empty() const;
	std::size_t size() const;

private:
	std::size_t m_maxPackets;
	std::deque<AVPacket *> m_packets;
	mutable std::mutex m_mutex;
	std::condition_variable m_notEmpty;
	std::condition_variable m_notFull;
	bool m_producerDone = false;
	bool m_stopped = false;
};

class FfmpegPlayback : public QObject
{
	Q_OBJECT
public:
	static QImage renderBitmapSubtitle(const AVSubtitleRect &rect);
	static bool isSubtitleCueVisible(qint64 ptsUs, qint64 startUs, qint64 endUs);
	/* Maps an AVColorSpace / AVColorRange value onto the
	 * sws_setColorspaceDetails() parameters so the YUV->RGB conversion
	 * honors the stream's color matrix and range instead of the
	 * BT.601/limited-range swscale defaults. */
	static int swsColorspaceId(int colorspace);
	static int swsSrcRange(int colorRange);

	struct SubtitleCue {
		QImage image;
		QRect sourceRect;
		qint64 startUs;
		qint64 endUs;
		int trackIndex;
		quint64 contentHash;
		bool isDvbSnapshot = false;
	};

	enum FinishStatus {
		Cancelled = 0, /* cancel()/stop() was requested */
		EndOfStream,   /* the source terminated cleanly */
		Error          /* open, probe or decode failure */
	};

	explicit FfmpegPlayback(QObject *parent = nullptr);
	~FfmpegPlayback() override;

	FfmpegPlayback(const FfmpegPlayback &) = delete;
	FfmpegPlayback &operator=(const FfmpegPlayback &) = delete;

	/*
	 * Starts a session on `path`.  `generation` tags every
	 * notification of this session.  `openDeadlineMs` bounds the
	 * probe/open phase only; it is disarmed once the input is open.
	 * Must not be called while a previous session is still running
	 * (stop() first).
	 */
	void start(const QString &path, quint64 generation, int openDeadlineMs,
		   const QString &forcedFormat = QString());

	/* Cancels the worker and waits for it to finish.  Thread-safe. */
	void stop();

	/*
	 * Picks the most recent decoded frame and drops the older ones
	 * (live presentation keeps the newest picture).  Returns false
	 * when no frame is queued.  If `ptsUs` is non-null, it receives the
	 * selected frame's PTS, or AV_NOPTS_VALUE.  Thread-safe.
	 */
	bool takeLatestFrame(QImage &frame, qint64 *ptsUs = nullptr);
	bool takeFrameForPresentation(qint64 masterPtsUs, QImage &frame,
				      qint64 *ptsUs = nullptr);
	static bool isFrameDue(qint64 framePtsUs, qint64 masterPtsUs,
			       qint64 lagToleranceUs, qint64 leadToleranceUs);
	/* Adjusts the presentation lead target from the mean measured A/V
	 * offset: fast convergence while video still leads, slow fine-tuning
	 * once converged, and a slow loosening step while the offset stays
	 * lagging (system load).  Bounded by the acceptability window. */
	void slideLeadTarget(qint64 meanOffsetUs);
	qint64 leadTargetUs() const
	{
		return m_leadTargetUs.load(std::memory_order_relaxed);
	}
	static bool isLiveAudioStale(bool liveInput, bool audioActive,
				     bool audioSeen, qint64 silenceMs);
	void markFramePresented(qint64 ptsUs);
	/* Live clock: anchor plus the sink's current playback position.
	 * positionUs() is a lightweight delay query plus arithmetic, so the
	 * presentation path sees a smoothly advancing clock instead of one
	 * sampled only when an audio block is written. */
	qint64 audioClockPtsUs() const
	{
		const qint64 anchorUs = m_audio.anchorPtsUs();
		if (anchorUs != AV_NOPTS_VALUE)
			return anchorUs + m_audio.positionUs();
		return m_audioClockPtsUs.load(std::memory_order_relaxed);
	}

	QSize videoSize() const;
	qint64 currentTimeMs() const
	{
		return m_currentTimeMs.load(std::memory_order_relaxed);
	}
	qint64 totalTimeMs() const
	{
		return m_totalTimeMs.load(std::memory_order_relaxed);
	}
	void seek(qint64 timeMs);
	bool isSeekable() const
	{
		return m_seekable.load(std::memory_order_relaxed);
	}
	QVector<qint64> chapterStartsMs() const;
	QMap<QString, QString> metadata() const;
	QStringList subtitleNames() const;
	QVector<SubtitleCue> subtitlesAt(qint64 ptsUs) const;
	int selectedSubtitle() const
	{
		return m_selectedSubtitle.load(std::memory_order_relaxed);
	}
	void setCurrentSubtitle(int index);
	bool addExternalSubtitle(const QUrl &url);

	QStringList audioStreamNames() const;
	int currentAudioStream() const
	{
		return m_selectedAudioStream.load(std::memory_order_relaxed);
	}
	void setAudioStream(int streamIndex);

	/*
	 * Deinterlace mode for video frames; applies to the running
	 * session and to the next one.  Values match
	 * MediaWidget::DeinterlaceMode: 0 disables deinterlacing, 1 is
	 * "discard" (no FFmpeg equivalent, reported once), 2 is bob and
	 * 5 is yadif2x (field doubling); other active values select yadif.
	 */
	void setDeinterlacing(int mode);

	/*
	 * Audio sink configuration.  Volume and mute apply to a running
	 * session immediately; the device name is picked up when the next
	 * session opens.  All of them are thread-safe.
	 */
	void setAudioDevice(const QString &device);
	void setVolume(int volume);
	void setMuted(bool muted);

	/* True while a DVB teletext page service was found in the
	 * current session; the media widget uses it to offer the
	 * interactive teletext viewer. */
	bool hasTeletext() const
	{
		return m_hasTeletext.load(std::memory_order_relaxed);
	}
	void setPaused(bool paused);

signals:
	void frameAvailable(quint64 generation);
	void videoSizeChanged(quint64 generation, QSize size);
	void sessionFinished(quint64 generation, int status);
	void chaptersChanged(quint64 generation);
	void metadataChanged(quint64 generation);
	void subtitlesChanged(quint64 generation);
	void audioStreamsChanged(quint64 generation);
	void seekCompleted(quint64 generation, qint64 timeMs, bool success);
	/* A newly decoded DVB teletext page, distinct from the previously
	 * emitted one.  Emitted from the subtitle worker thread. */
	void teletextPageAvailable(const QImage &page);

private:
	void run();
	void pushFrame(QImage &&frame, qint64 ptsUs);
	QImage renderSubtitleCueText(const QString &text) const;

	FfmpegInput m_input;
	std::thread m_thread;

	/* Per-stream decode workers fed by the demultiplexer through the
	 * bounded packet queues below.  stop() joins m_thread, whose run()
	 * joins these before returning. */
	std::thread m_videoThread;
	std::thread m_audioThread;
	std::thread m_subtitleThread;

	/* Packet-queue depths for the per-stream workers.  The video queue is
	 * deep enough to absorb a decoder start-up burst (hardware init can
	 * take seconds while the demultiplexer keeps reading) without the
	 * drop-oldest policy kicking in. */
	static constexpr std::size_t kMaxQueuedVideoPackets = 256;
	static constexpr std::size_t kMaxQueuedAudioPackets = 256;
	static constexpr std::size_t kMaxQueuedSubtitlePackets = 32;
	/* The demultiplexer waits below this depth before reading the next
	 * packet, so a full video queue never blocks the routing of audio. */
	static constexpr std::size_t kVideoQueueHighWater = 48;
	PacketQueue m_videoQueue{kMaxQueuedVideoPackets};
	PacketQueue m_audioQueue{kMaxQueuedAudioPackets};
	PacketQueue m_subtitleQueue{kMaxQueuedSubtitlePackets};

	/* Bumped on every successful seek so the workers flush their
	 * decoders and drop queued packets; m_seekTargetMs carries the new
	 * start offset for the video worker's timeline. */
	std::atomic<quint64> m_decodeGeneration{0};
	std::atomic<qint64> m_seekTargetMs{0};
	std::atomic<qint64> m_leadTargetUs{kVideoLeadAcceptUs};

	QString m_path;
	QString m_forcedFormat;
	quint64 m_generation = 0;
	int m_openDeadlineMs = 0;

	std::atomic<bool> m_cancelRequested{false};
	std::atomic<bool> m_paused{false};
	std::atomic<qint64> m_seekRequestMs{-1};
	std::atomic<bool> m_seekable{false};
	mutable std::mutex m_chapterMutex;
	QVector<qint64> m_chapterStartsMs;
	mutable std::mutex m_metadataMutex;
	QMap<QString, QString> m_metadata;
	mutable std::mutex m_subtitleMutex;
	QStringList m_subtitleNames;
	QVector<int> m_subtitleStreamIndexes;
	QVector<SubtitleCue> m_subtitleCues;
	QHash<int, QVector<qint64>> m_pendingDvbClear;
	std::atomic<int> m_selectedSubtitle{-1};
	std::atomic<bool> m_hasTeletext{false};
	std::atomic<int> m_deinterlaceMode{0};

	mutable std::mutex m_audioStreamsMutex;
	QStringList m_audioStreamNames;
	QVector<int> m_audioStreamIndexes;
	std::atomic<int> m_selectedAudioStream{-1};
	std::atomic<int> m_requestedAudioStream{-1};

	/* Audio sink configuration; guarded by m_audioSettingsMutex for
	 * the device name.  Volume and mute are atomic inside FfmpegAudio,
	 * so they reach a running session without this lock. */
	std::mutex m_audioSettingsMutex;
	QString m_audioDevice = QStringLiteral("default");
	FfmpegAudio m_audio;

	std::atomic<int> m_videoWidth{0};
	std::atomic<int> m_videoHeight{0};
	std::atomic<qint64> m_currentTimeMs{0};
	std::atomic<qint64> m_totalTimeMs{0};

	/* Set by run() before decoding starts; read by the same thread. */
	std::chrono::steady_clock::time_point m_wallStart;
	std::chrono::steady_clock::time_point m_lastSyncLog;

	std::atomic<qint64> m_displayedVideoPtsUs{INT64_MIN};
	/* Anchor for the reported playback time: the first decoded video
	 * frame of the session and the offset added by seeks. */
	std::atomic<qint64> firstPtsUs{AV_NOPTS_VALUE};
	std::atomic<qint64> seekOffsetMs{0};
	std::atomic<qint64> m_audioClockPtsUs{INT64_MIN};
	std::atomic<qint64> m_lastDecodedVideoPtsUs{INT64_MIN};
	std::atomic<quint64> m_frameQueueDrops{0};
	/* Set once the GUI has presented the first frame of the session
	 * (guarded by m_frameMutex).  Until then the queue-count cap and
	 * the too-late purge stay out of the way, so playback can start
	 * with a full buffer instead of dropping the opening frames. */
	bool m_firstFramePresented = false;

	/* BT.1359-1 quality telemetry for the current report window;
	 * guarded by m_frameMutex (the push and presentation paths update
	 * them under that lock, the sync report resets them). */
	qint64 m_qualityDisplayed = 0;
	qint64 m_qualityInSyncDetect = 0;
	qint64 m_qualityInSyncAccept = 0;
	qint64 m_qualityDropsBase = 0;

	std::mutex m_frameMutex;
	struct QueuedFrame {
		QImage image;
		qint64 ptsUs;
	};
	std::deque<QueuedFrame> m_frames;
	qint64 m_queuedFrameBytes = 0;
	bool m_notificationPending = false; /* guarded by m_frameMutex */

	/* Consecutive undecodable audio packets tolerated before the audio
	 * path gives up: a noisy live stream must not be silenced by a
	 * single corrupt packet. */
	static constexpr int kMaxAudioSendErrors = 5;

	static constexpr std::size_t kMaxQueuedFrames = 48;
	static constexpr qint64 kMaxQueuedFrameBytes = 256ll * 1024 * 1024;
	/* How far ahead of the audio clock the video decoder may run; keeps
	 * the frame queue inside its budget instead of overflowing it. */
	static constexpr qint64 kVideoDecodeLeadUs = 500000;
	/* Upper bound for a single pacing wait: a stalled audio clock must
	 * not hold the video worker (and through it the packet queues) in
	 * indefinitely. */
	static constexpr int kVideoPaceMaxWaitMs = 200;

	/* ITU-R BT.1359-1 audio/video offset windows.  The offset is the
	 * video PTS minus the audio clock at presentation time; a positive
	 * value means the video leads the audio.  The acceptability window
	 * also gates presentation: a frame inside it is shown even while it
	 * is out of sync, a frame outside it is dropped so the A/V delay
	 * stays bounded. */
	static constexpr qint64 kVideoLeadDetectUs = 45000;
	static constexpr qint64 kVideoLagDetectUs = 125000;
	static constexpr qint64 kVideoLeadAcceptUs = 90000;
	static constexpr qint64 kVideoLagAcceptUs = 185000;
	/* Adaptive lead target: the presentation gate starts at the full
	 * acceptability lead (video starts earlier) and slides down toward
	 * the measured A/V offset so the steady-state sync difference
	 * shrinks while the offset stays inside the acceptability window. */
	static constexpr qint64 kLeadTargetFloorUs = 0;
	static constexpr qint64 kLeadTargetStepUs = 10000;
	/* Fine-tuning and loosening rate once the target has converged,
	 * and the band of measured offsets that counts as converged. */
	static constexpr qint64 kLeadTargetStepSlowUs = 2000;
	static constexpr qint64 kLeadStableBandUs = 10000;
	static constexpr uint64_t kAnalyzeBytes = 2u << 20;
};

#endif /* FFMPEGPLAYBACK_H */
