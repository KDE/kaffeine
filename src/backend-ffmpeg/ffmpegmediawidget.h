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
#include <QList>
#include <QPair>
#include <QTimer>
#include <QUrl>

#include <atomic>
#include <cstdint>
#include <deque>

class FfmpegPlayback;
class QContextMenuEvent;
class QPainter;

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
	void setCurrentAudioStream(int currentAudioStream) override;
	void setCurrentSubtitle(int currentSubtitle) override;
	void setExternalSubtitle(const QUrl &subtitleUrl) override;
	void setCurrentChapter(int chapter) override;
	void setAspectRatio(MediaWidget::AspectRatio aspectRatio) override;
	void resizeToVideo(float scale) override;
	void setDeinterlacing(MediaWidget::DeinterlaceMode mode) override;
	bool jumpToPreviousChapter() override;
	bool jumpToNextChapter() override;

	QStringList getAudioDevices() override;
	void setAudioDevice(QString device) override;
	void setMuted(bool muted) override;
	void setVolume(int volume) override;

protected:
	void paintEvent(QPaintEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	bool eventFilter(QObject *obj, QEvent *event) override;

	void keyPressEvent(QKeyEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	bool teletextActive() const override { return m_teletextOpen; }
	void closeTeletext() override { closeTeletextViewer(); }
	bool hasTeletextViewer() const override { return true; }
	void openTeletext() override;
	void prevTeletextPage() override { stepTeletextPage(-1); }
	void nextTeletextPage() override { stepTeletextPage(1); }
	void contextMenuEvent(QContextMenuEvent *event) override;

	int updatePlaybackStatus() override;
	void updateCurrentTotalTime() override;
	void updateSeekable() override;
	void updateVideoSize() override;
	void updateChapters() override;
	void updateAudioStreams() override;
	void updateSubtitles() override;
	void updateMetadata() override;

private slots:
	void onFrameAvailable(quint64 generation);
	void onTeletextPage(const QImage &page);
	void presentDueFrame();
	void recordSyncSample();
	void onVideoSizeChanged(quint64 generation);
	void onSubtitlesChanged(quint64 generation);
	void onAudioStreamsChanged(quint64 generation);
	void onSessionFinished(quint64 generation, int status);
	void updateTimeDisplay();

private:
	void startSession(const QString &path, bool live,
			   const QString &forcedFormat = QString());
	void stopSession();
	QSize displaySize() const;
	QImage currentTeletextPage() const;
	void drawVideoFrame(QPainter &painter);
	void openTeletextViewer();
	void closeTeletextViewer();
	void stepTeletextPage(int delta);

	static constexpr int kOpenDeadlineMs = 5000;
	static constexpr int kMaxRetries = 2;
	static constexpr int kRetryDelayMs = 1000;

	FfmpegPlayback *m_playback = nullptr;
	QTimer *m_frameTimer = nullptr;
	QImage m_currentFrame;
	qint64 m_currentFramePtsUs = INT64_MIN;
	QImage m_scaledFrame;
	qint64 m_scaledFramePtsUs = INT64_MIN;
	QSize m_scaledFrameTargetSize;
	MediaWidget::AspectRatio m_cachedAspectRatio = MediaWidget::AspectRatioAuto;
	float m_cachedResizeFactor = 0;
	MediaWidget::AspectRatio m_aspectRatio = MediaWidget::AspectRatioAuto;
	float m_resizeFactor = 0;
	MediaWidget::DeinterlaceMode m_deinterlaceMode =
		MediaWidget::DeinterlaceDisabled;
	qint64 m_syncFirstFramePtsUs = INT64_MIN;
	qint64 m_lastSyncSamplePtsUs = INT64_MIN;
	quint64 m_syncFrameCount = 0;
	quint64 m_syncFramesInRange = 0;
	qint64 m_syncMinOffsetUs = INT64_MAX;
	qint64 m_syncMaxOffsetUs = INT64_MIN;
	std::deque<qint64> m_syncOffsetWindow;
	static constexpr std::size_t kSyncOffsetWindowSamples = 250;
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
	QString m_audioDevice = QStringLiteral("default");
	int m_volume = 100;
	bool m_muted = false;
	QTimer *m_updateTimer = nullptr;
	QElapsedTimer m_sessionTimer;
	quint64 m_generation = 0;
	QString m_sessionPath;
	bool m_sessionLive = false;
	QString m_sessionFormat;
	int m_retries = 0;
	bool m_firstFrameLogged = false;
	std::atomic<bool> m_sessionActive{false};
	std::atomic<bool> m_paused{false};
	/*
	 * Basic interactive teletext viewer.  The backend emits each newly
	 * decoded DVB teletext page; the viewer shows the most recently
	 * broadcast pages full screen in place of the video and walks
	 * through them with the mouse or the arrow keys.  Page numbers,
	 * FLOF/TOP colour links and subpages are not implemented: they
	 * would need a full EN 300 706 page parser, which this viewer
	 * deliberately does not carry.
	 */
	bool m_teletextOpen = false;
	QList<QPair<qint64, QImage>> m_teletextPages;
	int m_teletextIndex = -1;
	static constexpr int kMaxTeletextPages = 12;
};

#endif /* FFMPEG_MEDIA_WIDGET_H */
