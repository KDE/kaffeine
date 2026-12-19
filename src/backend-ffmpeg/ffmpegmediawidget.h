/*
 * ffmpegmediawidget.h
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

#ifndef FFMPEG_MEDIA_WIDGET_H
#define FFMPEG_MEDIA_WIDGET_H

#include "../abstractmediawidget.h"

#include <QElapsedTimer>
#include <QImage>
#include <QTimer>

#include <atomic>
#include <cstdint>

class FfmpegPlayback;

class FfmpegMediaWidget : public DummyMediaWidget
{
	Q_OBJECT
public:
	explicit FfmpegMediaWidget(QWidget *parent);
	~FfmpegMediaWidget() override;

	static AbstractMediaWidget *createFfmpegMediaWidget(QWidget *parent);

	void play(const MediaSource &source) override;
	void stop() override;
	void setPaused(bool paused) override;
	void seek(int time) override;
	void setCurrentSubtitle(int currentSubtitle) override;
	void setCurrentChapter(int chapter) override;
	bool jumpToPreviousChapter() override;
	bool jumpToNextChapter() override;

	QStringList getAudioDevices() override;
	void setAudioDevice(QString device) override;
	void setMuted(bool muted) override;
	void setVolume(int volume) override;

protected:
	void paintEvent(QPaintEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;

	int updatePlaybackStatus() override;
	void updateCurrentTotalTime() override;
	void updateSeekable() override;
	void updateVideoSize() override;
	void updateChapters() override;
	void updateSubtitles() override;

private slots:
	void onFrameAvailable(quint64 generation);
	void presentDueFrame();
	void recordSyncSample();
	void onVideoSizeChanged(quint64 generation);
	void onSubtitlesChanged(quint64 generation);
	void onSessionFinished(quint64 generation, int status);
	void updateTimeDisplay();

private:
	void startSession(const QString &path, bool live);
	void stopSession();

	static constexpr int kOpenDeadlineMs = 5000;
	static constexpr int kMaxRetries = 2;
	static constexpr int kRetryDelayMs = 1000;

	FfmpegPlayback *m_playback = nullptr;
	QTimer *m_frameTimer = nullptr;
	QImage m_currentFrame;
	qint64 m_currentFramePtsUs = INT64_MIN;
	/* Cached smooth-scaled copy of m_currentFrame, so repaints
	 * triggered by unrelated UI activity never re-run the (expensive)
	 * full-resolution scale on the GUI thread. */
	QImage m_scaledFrame;
	qint64 m_scaledFramePtsUs = INT64_MIN;
	QSize m_scaledFrameTargetSize;
	qint64 m_syncFirstFramePtsUs = INT64_MIN;
	qint64 m_lastSyncSamplePtsUs = INT64_MIN;
	quint64 m_syncFrameCount = 0;
	quint64 m_syncFramesInRange = 0;
	qint64 m_syncMinOffsetUs = INT64_MAX;
	qint64 m_syncMaxOffsetUs = INT64_MIN;
	/* Temporary presentation-timing diagnostics (drop once the
	 * presentation bottleneck is resolved): inter-frame interval and
	 * paintEvent duration, reported every 5 s. */
	QTimer *m_diagTimer = nullptr;
	qint64 m_lastPresentNs = 0;
	qint64 m_lastPaintPtsUs = INT64_MIN;
	quint64 m_ivCount = 0;
	double m_ivMeanNs = 0.0;
	double m_ivM2Ns = 0.0;
	qint64 m_ivMinNs = INT64_MAX;
	qint64 m_ivMaxNs = INT64_MIN;
	quint64 m_pdCount = 0;
	double m_pdMeanNs = 0.0;
	double m_pdM2Ns = 0.0;
	qint64 m_pdMinNs = INT64_MAX;
	qint64 m_pdMaxNs = INT64_MIN;
	/* Audio sink preferences; applied to each new playback session. */
	QString m_audioDevice = QStringLiteral("default");
	int m_volume = 100;
	bool m_muted = false;
	QTimer *m_updateTimer = nullptr;
	QElapsedTimer m_sessionTimer;
	quint64 m_generation = 0;
	QString m_sessionPath;
	bool m_sessionLive = false;
	int m_retries = 0;
	bool m_firstFrameLogged = false;
	std::atomic<bool> m_sessionActive{false};
	std::atomic<bool> m_paused{false};
};

#endif /* FFMPEG_MEDIA_WIDGET_H */
