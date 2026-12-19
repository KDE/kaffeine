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

#include <QImage>
#include <QObject>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

struct AVSubtitleRect;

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
	void start(const QString &path, quint64 generation, int openDeadlineMs);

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
			       qint64 toleranceUs = 40000);
	static bool isLiveAudioStale(bool liveInput, bool audioActive,
				     bool audioSeen, qint64 silenceMs);
	void markFramePresented(qint64 ptsUs);
	qint64 audioClockPtsUs() const
	{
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
	QStringList subtitleNames() const;
	QVector<SubtitleCue> subtitlesAt(qint64 ptsUs) const;
	int selectedSubtitle() const
	{
		return m_selectedSubtitle.load(std::memory_order_relaxed);
	}
	void setCurrentSubtitle(int index);

	/*
	 * Audio sink configuration.  Volume and mute apply to a running
	 * session immediately; the device name is picked up when the next
	 * session opens.  All of them are thread-safe.
	 */
	void setAudioDevice(const QString &device);
	void setVolume(int volume);
	void setMuted(bool muted);
	void setPaused(bool paused);

signals:
	void frameAvailable(quint64 generation);
	void videoSizeChanged(quint64 generation, QSize size);
	void sessionFinished(quint64 generation, int status);
	void chaptersChanged(quint64 generation);
	void subtitlesChanged(quint64 generation);
	void seekCompleted(quint64 generation, qint64 timeMs, bool success);

private:
	void run();
	void pushFrame(QImage &&frame, qint64 ptsUs);

	FfmpegInput m_input;
	std::thread m_thread;

	QString m_path;
	quint64 m_generation = 0;
	int m_openDeadlineMs = 0;

	std::atomic<bool> m_cancelRequested{false};
	std::atomic<bool> m_paused{false};
	std::atomic<qint64> m_seekRequestMs{-1};
	std::atomic<bool> m_seekable{false};
	mutable std::mutex m_chapterMutex;
	QVector<qint64> m_chapterStartsMs;
	mutable std::mutex m_subtitleMutex;
	QStringList m_subtitleNames;
	QVector<int> m_subtitleStreamIndexes;
	QVector<SubtitleCue> m_subtitleCues;
	std::atomic<int> m_selectedSubtitle{-1};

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

	/* ITU-R BT.1359-1 audio/video offset windows.  The offset is the
	 * video PTS minus the audio clock at presentation time; a positive
	 * value means the video leads the audio. */
	static constexpr qint64 kVideoLeadDetectUs = 45000;
	static constexpr qint64 kVideoLagDetectUs = 125000;
	static constexpr qint64 kVideoLeadAcceptUs = 90000;
	static constexpr qint64 kVideoLagAcceptUs = 185000;
	static constexpr uint64_t kAnalyzeBytes = 2u << 20;
};

#endif /* FFMPEGPLAYBACK_H */
