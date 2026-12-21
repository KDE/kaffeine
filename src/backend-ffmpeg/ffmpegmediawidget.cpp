/*
 * ffmpegmediawidget.cpp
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

#include "ffmpegmediawidget.h"
#include "ffmpegplayback.h"
#include "ffmpegaudio.h"

#include "../backendregistry.h"
#include "../log.h"

#include <QPainter>
#include <QResizeEvent>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QKeyEvent>
#include <QMouseEvent>

#include <QDebug>

#include <algorithm>
#include <cmath>

extern "C" {
#include <libavutil/avutil.h>
}

FfmpegMediaWidget::FfmpegMediaWidget(QWidget *parent)
    : DummyMediaWidget(parent)
{
	/* The shared media widget is focusable as well; the teletext
	 * viewer keys arrive while the video is focused. */
	setFocusPolicy(Qt::StrongFocus);
	/*
	 * The viewer's keys are handled by an application-level filter:
	 * without a window manager the X input focus may sit on the top
	 * level window instead of the widget, and browsing must not
	 * depend on which window holds the focus.
	 */
	qApp->installEventFilter(this);

	/* Touch a libavutil symbol so the link is exercised as well. */
	qInfo() << "FFmpeg backend selected, libav" << av_version_info();

	m_updateTimer = new QTimer(this);
	m_updateTimer->setInterval(500);
	connect(m_updateTimer, &QTimer::timeout, this,
	       &FfmpegMediaWidget::updateTimeDisplay);

	m_frameTimer = new QTimer(this);
	m_frameTimer->setInterval(16);
	connect(m_frameTimer, &QTimer::timeout, this,
		&FfmpegMediaWidget::presentDueFrame);

}

FfmpegMediaWidget::~FfmpegMediaWidget()
{
	stopSession();
}

AbstractMediaWidget *
FfmpegMediaWidget::createFfmpegMediaWidget(QWidget *parent)
{
	return new FfmpegMediaWidget(parent);
}

void FfmpegMediaWidget::play(const MediaSource &source)
{
	stopSession();
	addPendingUpdates(PlaybackStatus | CurrentTotalTime | Seekable | Chapters |
			  AudioStreams | Subtitles);

	const MediaSource::Type sourceType = source.getType();

	/*
	 * Local files are opened by path; remote sources (http, rtp, mms,
	 * …) are passed to libavformat as URL strings and opened with the
	 * matching protocol handler.
	 */
	QString path = source.getUrl().toLocalFile();
	if (path.isEmpty())
		path = source.getUrl().toString();
	if (path.isEmpty()) {
		qCWarning(logMediaWidget) << "FFmpeg backend: unsupported source"
					  << source.getUrl().toString();
		return;
	}

	/*
	 * Optical media cannot be autodetected from a block device or a
	 * DVD folder, so pin the demuxer: audio CDs go through the
	 * libcdio indev, VideoCD and SVCD are MPEG program stream, and
	 * DVD-Video (also .iso images, as the VLC backend treats them)
	 * through dvdvideo.
	 */
	QString forcedFormat;
	if (sourceType == MediaSource::AudioCd)
		forcedFormat = QStringLiteral("libcdio");
	else if (sourceType == MediaSource::VideoCd)
		forcedFormat = QStringLiteral("mpeg");
	else if (sourceType == MediaSource::Dvd)
		forcedFormat = QStringLiteral("dvdvideo");
	else if (sourceType == MediaSource::Url &&
		 path.endsWith(QLatin1String(".iso"), Qt::CaseInsensitive))
		forcedFormat = QStringLiteral("dvdvideo");

	m_retries = 0;

	startSession(path, sourceType == MediaSource::Dvb, forcedFormat);
}

void FfmpegMediaWidget::stop()
{
	stopSession();
	addPendingUpdates(PlaybackStatus | CurrentTotalTime | Subtitles |
			  AudioStreams);
}

void FfmpegMediaWidget::setPaused(bool paused)
{
	m_paused.store(paused, std::memory_order_release);
	if (m_playback)
		m_playback->setPaused(paused);
	addPendingUpdates(PlaybackStatus);
}

void FfmpegMediaWidget::seek(int time)
{
	if (!m_sessionLive && m_playback)
		m_playback->seek(time);
}

void FfmpegMediaWidget::setCurrentAudioStream(int currentAudioStream)
{
	if (!m_playback)
		return;
	m_playback->setAudioStream(currentAudioStream);
	this->currentAudioStream = currentAudioStream;
}

void FfmpegMediaWidget::setCurrentSubtitle(int selected)
{
	if (!m_playback)
		return;
	const int track = selected > 0 ? selected - 1 : -1;
	m_playback->setCurrentSubtitle(track);
	currentSubtitle = selected;
	const QStringList names = m_playback->subtitleNames();
	if (track >= 0 && track < names.size() &&
	    names.at(track).startsWith(QStringLiteral("Teletext"))) {
		/* Selecting the teletext track shows the interactive
		 * viewer instead of a cue overlay. */
		openTeletextViewer();
	} else {
		closeTeletextViewer();
	}
	update();
}

void FfmpegMediaWidget::setExternalSubtitle(const QUrl &subtitleUrl)
{
	if (!m_playback)
		return;
	m_playback->addExternalSubtitle(subtitleUrl);
}

void FfmpegMediaWidget::setCurrentChapter(int chapter)
{
	const QVector<qint64> starts = m_playback
					    ? m_playback->chapterStartsMs()
					    : QVector<qint64>();
	if (chapter >= 1 && chapter <= starts.size())
		seek(static_cast<int>(starts.at(chapter - 1)));
}

void FfmpegMediaWidget::setAspectRatio(MediaWidget::AspectRatio aspectRatio)
{
	if (aspectRatio == m_aspectRatio)
		return;
	m_aspectRatio = aspectRatio;
	update();
}

void FfmpegMediaWidget::resizeToVideo(float scale)
{
	if (scale <= 0)
		scale = 0;
	if (scale == m_resizeFactor)
		return;
	m_resizeFactor = scale;
	update();
}

void FfmpegMediaWidget::setDeinterlacing(MediaWidget::DeinterlaceMode mode)
{
	if (mode == m_deinterlaceMode)
		return;
	m_deinterlaceMode = mode;
	if (m_playback)
		m_playback->setDeinterlacing(static_cast<int>(mode));
}

bool FfmpegMediaWidget::jumpToPreviousChapter()
{
	const QVector<qint64> starts = m_playback
					    ? m_playback->chapterStartsMs()
					    : QVector<qint64>();
	const qint64 now = m_playback ? m_playback->currentTimeMs() : 0;
	for (int i = starts.size() - 1; i >= 0; --i) {
		if (starts.at(i) < now - 1000) {
			seek(static_cast<int>(starts.at(i)));
			return true;
		}
	}
	return false;
}

bool FfmpegMediaWidget::jumpToNextChapter()
{
	const QVector<qint64> starts = m_playback
					    ? m_playback->chapterStartsMs()
					    : QVector<qint64>();
	const qint64 now = m_playback ? m_playback->currentTimeMs() : 0;
	for (qint64 start : starts) {
		if (start > now + 1000) {
			seek(static_cast<int>(start));
			return true;
		}
	}
	return false;
}

QStringList FfmpegMediaWidget::getAudioDevices()
{
	return FfmpegAudio::deviceNames();
}

void FfmpegMediaWidget::setAudioDevice(QString device)
{
	if (device.isEmpty())
		device = QStringLiteral("default");
	m_audioDevice = device;
	if (m_playback)
		m_playback->setAudioDevice(device);
}

void FfmpegMediaWidget::setMuted(bool muted)
{
	m_muted = muted;
	if (m_playback)
		m_playback->setMuted(muted);
}

void FfmpegMediaWidget::setVolume(int volume)
{
	m_volume = volume;
	if (m_playback)
		m_playback->setVolume(volume);
}

void FfmpegMediaWidget::startSession(const QString &path, bool live,
					     const QString &forcedFormat)
{
	m_sessionPath = path;
	m_sessionLive = live;
	m_sessionFormat = forcedFormat;
	m_sessionTimer.start();
	m_firstFrameLogged = false;
	++m_generation;
	m_sessionActive.store(true, std::memory_order_release);
	m_paused.store(false, std::memory_order_release);
	m_currentFrame = QImage();
	m_currentFramePtsUs = INT64_MIN;
	m_syncFirstFramePtsUs = INT64_MIN;
	m_lastSyncSamplePtsUs = INT64_MIN;
	m_syncFrameCount = 0;
	m_syncFramesInRange = 0;
	m_syncMinOffsetUs = INT64_MAX;
	m_syncMaxOffsetUs = INT64_MIN;
	m_syncOffsetWindow.clear();


	qCInfo(logMediaWidget) << "FFmpeg backend: starting"
			   << (live ? "live DVB" : "file")
			   << "session for" << path;

	/* Teletext pages of the previous session must not survive. */
	m_teletextOpen = false;
	m_teletextPages.clear();
	m_teletextIndex = -1;

	m_playback = new FfmpegPlayback(this);
	connect(m_playback, &FfmpegPlayback::frameAvailable, this,
		&FfmpegMediaWidget::onFrameAvailable, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::videoSizeChanged, this,
		&FfmpegMediaWidget::onVideoSizeChanged, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::chaptersChanged, this,
		[this](quint64 generation) {
			if (generation == m_generation)
				addPendingUpdates(Seekable | Chapters);
		}, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::metadataChanged, this,
		[this](quint64 generation) {
			if (generation == m_generation)
				addPendingUpdates(Metadata);
		}, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::subtitlesChanged, this,
		&FfmpegMediaWidget::onSubtitlesChanged, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::audioStreamsChanged, this,
		&FfmpegMediaWidget::onAudioStreamsChanged, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::sessionFinished, this,
		&FfmpegMediaWidget::onSessionFinished, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::teletextPageAvailable, this,
		&FfmpegMediaWidget::onTeletextPage, Qt::QueuedConnection);
	/* Apply the stored audio preferences to the new session. */
	m_playback->setAudioDevice(m_audioDevice);
	m_playback->setVolume(m_volume);
	m_playback->setMuted(m_muted);
	/* The deinterlace mode applies to the new session as well. */
	m_playback->setDeinterlacing(static_cast<int>(m_deinterlaceMode));

	m_playback->start(path, m_generation, kOpenDeadlineMs, forcedFormat);
	m_updateTimer->start();
	m_frameTimer->start();

	addPendingUpdates(PlaybackStatus);
}

void FfmpegMediaWidget::stopSession()
{
	m_teletextOpen = false;
	m_teletextPages.clear();
	m_teletextIndex = -1;
	m_sessionActive.store(false, std::memory_order_release);
	m_updateTimer->stop();
	m_frameTimer->stop();
	if (m_playback) {
		m_playback->stop();
		delete m_playback;
		m_playback = nullptr;
	}
}

void FfmpegMediaWidget::onFrameAvailable(quint64 generation)
{
	if (generation != m_generation)
		return;

	presentDueFrame();
}

void FfmpegMediaWidget::presentDueFrame()
{
	if (!m_playback || m_paused.load(std::memory_order_acquire))
		return;

	QImage frame;
	qint64 framePtsUs = INT64_MIN;
	const qint64 audioClockPtsUs = m_playback->audioClockPtsUs();
	const bool haveFrame = audioClockPtsUs == INT64_MIN
		? m_playback->takeLatestFrame(frame, &framePtsUs)
		: m_playback->takeFrameForPresentation(audioClockPtsUs, frame,
						       &framePtsUs);
	if (!haveFrame)
		return;

	m_currentFrame = std::move(frame);
	m_currentFramePtsUs = framePtsUs;
	if (!m_firstFrameLogged) {
		m_firstFrameLogged = true;
		qCInfo(logMediaWidget) << "FFmpeg backend: first frame"
				       << m_sessionTimer.elapsed() << "ms after session start";
	}

	update();
}

void FfmpegMediaWidget::onVideoSizeChanged(quint64 generation)
{
	if (generation != m_generation)
		return;

	addPendingUpdates(VideoSize);
}

void FfmpegMediaWidget::onSubtitlesChanged(quint64 generation)
{
	if (generation == m_generation)
		addPendingUpdates(Subtitles);
}

void FfmpegMediaWidget::onAudioStreamsChanged(quint64 generation)
{
	if (generation == m_generation)
		addPendingUpdates(AudioStreams);
}

void FfmpegMediaWidget::onSessionFinished(quint64 generation, int status)
{
	if (generation != m_generation)
		return;

	m_sessionActive.store(false, std::memory_order_release);
	m_updateTimer->stop();
	m_frameTimer->stop();
	addPendingUpdates(PlaybackStatus | CurrentTotalTime);
	if (status == FfmpegPlayback::EndOfStream && !m_sessionLive)
		addPendingUpdates(PlaybackFinished);

	/*
	 * A live pipe may not produce data yet while the tuner is still
	 * locking: retry a bounded number of times before giving up.
	 */
	if (status == FfmpegPlayback::Error && m_sessionLive &&
	    m_retries < kMaxRetries) {
		++m_retries;
		const quint64 retryGeneration = m_generation;
		QTimer::singleShot(kRetryDelayMs, this, [this, retryGeneration]() {
			if (retryGeneration == m_generation &&
			    !m_sessionActive.load(std::memory_order_relaxed))
				startSession(m_sessionPath, m_sessionLive,
					      m_sessionFormat);
		});
	}
}

void FfmpegMediaWidget::updateTimeDisplay()
{
	if (m_sessionActive.load(std::memory_order_acquire))
		addPendingUpdates(CurrentTotalTime | Chapters);
}

int FfmpegMediaWidget::updatePlaybackStatus()
{
	const MediaWidget::PlaybackStatus oldStatus = playbackStatus;

	if (!m_sessionActive.load(std::memory_order_acquire))
		playbackStatus = MediaWidget::Idle;
	else
		playbackStatus = m_paused.load(std::memory_order_acquire)
				     ? MediaWidget::Paused
				     : MediaWidget::Playing;

	return oldStatus != playbackStatus;
}

void FfmpegMediaWidget::updateCurrentTotalTime()
{
	if (!m_playback || !m_sessionActive.load(std::memory_order_acquire)) {
		currentTime = 0;
		totalTime = 0;
		return;
	}

	currentTime = static_cast<int>(m_playback->currentTimeMs());
	totalTime = static_cast<int>(m_playback->totalTimeMs());
}

void FfmpegMediaWidget::updateSeekable()
{
	seekable = !m_sessionLive && m_playback && m_playback->isSeekable();
}

void FfmpegMediaWidget::updateVideoSize()
{
	videoSize = m_playback ? m_playback->videoSize() : QSize();
}

void FfmpegMediaWidget::updateChapters()
{
	const QVector<qint64> starts = m_playback
					    ? m_playback->chapterStartsMs()
					    : QVector<qint64>();
	chapterCount = starts.size();
	currentChapter = 0;
	const qint64 now = m_playback ? m_playback->currentTimeMs() : 0;
	for (int i = 0; i < starts.size(); ++i) {
		if (starts.at(i) <= now)
			currentChapter = i + 1;
		else
			break;
	}
}

void FfmpegMediaWidget::updateAudioStreams()
{
	audioStreams =
	    m_playback ? m_playback->audioStreamNames() : QStringList();
	const int selected = m_playback ? m_playback->currentAudioStream() : -1;
	currentAudioStream = selected >= 0 && selected < audioStreams.size()
			      ? selected
			      : -1;
}

void FfmpegMediaWidget::updateSubtitles()
{
	subtitles = m_playback ? m_playback->subtitleNames() : QStringList();
	const int selected = m_playback ? m_playback->selectedSubtitle() : -1;
	currentSubtitle = selected >= 0 && selected < subtitles.size()
			  ? selected + 1
			  : 0;
}

void FfmpegMediaWidget::updateMetadata()
{
	metadata.clear();
	if (!m_playback)
		return;
	const QMap<QString, QString> sourceMetadata =
	    m_playback->metadata();
	for (auto it = sourceMetadata.constBegin();
	     it != sourceMetadata.constEnd(); ++it) {
		const QString key = it.key().toLower();
		if (key == QStringLiteral("title"))
			metadata.insert(MediaWidget::Title, it.value());
		else if (key == QStringLiteral("artist"))
			metadata.insert(MediaWidget::Artist, it.value());
		else if (key == QStringLiteral("album"))
			metadata.insert(MediaWidget::Album, it.value());
		else if (key == QStringLiteral("track"))
			metadata.insert(MediaWidget::TrackNumber,
				       it.value());
	}
}

static qreal forcedAspectRatio(MediaWidget::AspectRatio aspectRatio)
{
	switch (aspectRatio) {
	case MediaWidget::AspectRatio1_1:
		return 1.0;
	case MediaWidget::AspectRatio4_3:
		return 4.0 / 3.0;
	case MediaWidget::AspectRatio5_4:
		return 5.0 / 4.0;
	case MediaWidget::AspectRatio16_9:
		return 16.0 / 9.0;
	case MediaWidget::AspectRatio16_10:
		return 16.0 / 10.0;
	case MediaWidget::AspectRatio221_100:
		return 221.0 / 100.0;
	case MediaWidget::AspectRatio235_100:
		return 235.0 / 100.0;
	case MediaWidget::AspectRatio239_100:
		return 239.0 / 100.0;
	case MediaWidget::AspectRatioAuto:
		break;
	}
	return 0;
}

/* Size the frame must be scaled to for display: the source aspect
 * ratio fitted into the widget, the source ratio distorted to a
 * user-selected one, or a multiple of the decoded size. */
QSize FfmpegMediaWidget::displaySize() const
{
	const QSize frameSize = m_currentFrame.size();
	qreal aspect = forcedAspectRatio(m_aspectRatio);
	if (aspect <= 0 && frameSize.height() > 0)
		aspect = static_cast<qreal>(frameSize.width()) /
			 frameSize.height();

	if (m_resizeFactor > 0) {
		const int width = qRound(frameSize.width() * m_resizeFactor);
		if (aspect > 0)
			return QSize(width, qRound(width / aspect));
		return QSize(width, qRound(frameSize.height() * m_resizeFactor));
	}

	const QSize widgetSize = size();
	if (widgetSize.isEmpty() || aspect <= 0)
		return frameSize.scaled(widgetSize, Qt::KeepAspectRatio);

	QSize scaled = widgetSize;
	if (static_cast<qreal>(scaled.width()) / scaled.height() > aspect)
		scaled.setWidth(qRound(scaled.height() * aspect));
	else
		scaled.setHeight(qRound(scaled.width() / aspect));
	return scaled;
}

void FfmpegMediaWidget::paintEvent(QPaintEvent *)
{
	/*
	 * Mark the frame about to be drawn before drawing: the playback
	 * clock must already carry this frame's pts when drawVideoFrame()
	 * selects the captions, or they would be chosen for a stale time.
	 */
	if (m_playback)
		m_playback->markFramePresented(m_currentFramePtsUs);
	QPainter painter(this);
	painter.fillRect(rect(), Qt::black);
	if (m_teletextOpen) {
		/* The viewer shows the teletext page in place of the video. */
		const QImage page = currentTeletextPage();
		if (!page.isNull()) {
			/* Teletext pages fill the video area; their broadcast
			 * geometry does not match the stream aspect. */
			const QImage scaledPage = page.scaled(
				size(), Qt::IgnoreAspectRatio, Qt::FastTransformation);
			const int pageX = (width() - scaledPage.width()) / 2;
			const int pageY = (height() - scaledPage.height()) / 2;
			painter.drawImage(QPoint(pageX, pageY), scaledPage);
		}
	} else if (!m_currentFrame.isNull()) {
		drawVideoFrame(painter);
	}

	if (m_playback) {
		recordSyncSample();
	}
}

void FfmpegMediaWidget::recordSyncSample()
{
	if (!m_sessionLive || !m_playback ||
	    m_currentFramePtsUs == INT64_MIN)
		return;
	if (m_syncFirstFramePtsUs == INT64_MIN) {
		m_syncFirstFramePtsUs = m_currentFramePtsUs;
		return;
	}
	if (m_currentFramePtsUs < m_syncFirstFramePtsUs + 10000000 ||
	    m_currentFramePtsUs == m_lastSyncSamplePtsUs)
		return;

	const qint64 audioPtsUs = m_playback->audioClockPtsUs();
	if (audioPtsUs == INT64_MIN)
		return;

	m_lastSyncSamplePtsUs = m_currentFramePtsUs;
	const qint64 offsetUs = m_currentFramePtsUs - audioPtsUs;
	++m_syncFrameCount;
	m_syncOffsetWindow.push_back(offsetUs);
	if (m_syncOffsetWindow.size() > kSyncOffsetWindowSamples)
		m_syncOffsetWindow.pop_front();
	/* BT.1359-1 acceptability window: video lag up to 185 ms, lead up to
	 * 90 ms (offset = video PTS minus audio clock). */
	if (offsetUs >= -185000 && offsetUs <= 90000)
		++m_syncFramesInRange;
	m_syncMinOffsetUs = std::min(m_syncMinOffsetUs, offsetUs);
	m_syncMaxOffsetUs = std::max(m_syncMaxOffsetUs, offsetUs);

	if (m_syncFrameCount % 250 == 0) {
		const double inRangePercent =
			100.0 * m_syncFramesInRange / m_syncFrameCount;
		qint64 offsetSum = 0;
		for (const qint64 offset : m_syncOffsetWindow)
			offsetSum += offset;
		const qint64 meanOffsetUs =
			offsetSum / static_cast<qint64>(m_syncOffsetWindow.size());
		m_playback->slideLeadTarget(meanOffsetUs);
		qCInfo(logMediaWidget) << "FFmpeg backend: ITU-R BT.1359 frame sync"
				       << "frames" << m_syncFrameCount
				       << "in range [-185,+90] ms" << m_syncFramesInRange
				       << "(" << QString::number(inRangePercent, 'f', 2) << "%),"
				       << "observed offset range"
				       << m_syncMinOffsetUs / 1000 << "to"
				       << m_syncMaxOffsetUs / 1000 << "ms"
				       << ", lead target" << m_playback->leadTargetUs() / 1000
				       << "ms";
	}
}

void FfmpegMediaWidget::resizeEvent(QResizeEvent *event)
{
	DummyMediaWidget::resizeEvent(event);
	update();
}

void FfmpegMediaWidget::drawVideoFrame(QPainter &painter)
{
	/* Scale the frame once per presented picture and cache it: a paint
	 * triggered by unrelated UI activity must not re-run the
	 * full-resolution smooth scale on the GUI thread, which would starve
	 * the frame timer and let the displayed picture drift from the
	 * audio master during decoder bursts. */
	if (m_scaledFramePtsUs != m_currentFramePtsUs ||
	    m_scaledFrameTargetSize != size() ||
	    m_cachedAspectRatio != m_aspectRatio ||
	    m_cachedResizeFactor != m_resizeFactor) {
		const QSize scaled = displaySize();
		const Qt::TransformationMode scaleMode = m_sessionLive
			? Qt::FastTransformation : Qt::SmoothTransformation;
		const Qt::AspectRatioMode aspectMode =
			m_aspectRatio == MediaWidget::AspectRatioAuto &&
			    m_resizeFactor <= 0
			? Qt::KeepAspectRatio : Qt::IgnoreAspectRatio;
		m_scaledFrame =
			m_currentFrame.scaled(scaled, aspectMode, scaleMode);
		m_scaledFramePtsUs = m_currentFramePtsUs;
		m_scaledFrameTargetSize = size();
		m_cachedAspectRatio = m_aspectRatio;
		m_cachedResizeFactor = m_resizeFactor;
	}

	const QSize scaled = m_scaledFrame.size();
	const QRect target((width() - scaled.width()) / 2,
			   (height() - scaled.height()) / 2,
			   scaled.width(), scaled.height());
	painter.drawImage(target, m_scaledFrame);
	if (m_playback && m_currentFrame.width() > 0 && m_currentFrame.height() > 0) {
		const qreal scaleX = static_cast<qreal>(target.width()) /
				     m_currentFrame.width();
		const qreal scaleY = static_cast<qreal>(target.height()) /
				     m_currentFrame.height();
		for (const FfmpegPlayback::SubtitleCue &cue :
		     m_playback->subtitlesAt(m_playback->currentTimeMs() * 1000)) {
			const QRectF subtitleTarget(
				target.x() + cue.sourceRect.x() * scaleX,
				target.y() + cue.sourceRect.y() * scaleY,
				cue.sourceRect.width() * scaleX,
				cue.sourceRect.height() * scaleY);
			painter.drawImage(subtitleTarget, cue.image);
		}
	}
}

QImage FfmpegMediaWidget::currentTeletextPage() const
{
	if (m_teletextPages.isEmpty() || m_teletextIndex < 0 ||
	    m_teletextIndex >= m_teletextPages.size())
		return QImage();
	return m_teletextPages.at(m_teletextIndex).second;
}

void FfmpegMediaWidget::onTeletextPage(const QImage &page)
{
	/*
	 * The transmitter sweeps the whole teletext magazine far faster
	 * than a person reads it, so a viewer that follows the stream
	 * only blurs: once open, the ring freezes at the pages already
	 * received (filled up to the limit first, so an open with an
	 * empty buffer still captures something).  Escape closes the
	 * viewer; opening again captures a fresh window.
	 */
	if (m_teletextOpen && m_teletextPages.size() >= kMaxTeletextPages)
		return;
	/*
	 * The broadcast repeats pages with row updates; those arrive
	 * much more often than real page changes and differ only in a
	 * few rows.  Keep only the distinct pages so the ring holds a
	 * browsable history instead of a churn of near-identical frames.
	 */
	static QImage lastPage;
	if (!lastPage.isNull() && lastPage.size() == page.size()) {
		int diff = 0;
		int samples = 0;
		for (int y = 0; y < page.height(); y += 4) {
			for (int x = 0; x < page.width(); x += 4) {
				++samples;
				if (lastPage.pixel(x, y) != page.pixel(x, y))
					++diff;
			}
		}
		if (samples > 0 && 100.0 * diff / samples < 25.0)
			return;
	}
	lastPage = page;
	m_teletextPages.append(qMakePair(QDateTime::currentMSecsSinceEpoch(), page));
	while (m_teletextPages.size() > kMaxTeletextPages) {
		m_teletextPages.removeFirst();
		/* Dropping the oldest entry shifts every remaining page
		 * one slot down; follow it so the selection stays on the
		 * page the user picked.  New pages must not pull the
		 * view away while the viewer is open. */
		if (m_teletextIndex > 0)
			--m_teletextIndex;
	}
	if (m_teletextOpen)
		update();
}

void FfmpegMediaWidget::openTeletextViewer()
{
	if (!m_playback || !m_playback->hasTeletext())
		return;
	m_teletextOpen = true;
	m_teletextIndex = m_teletextPages.size() - 1;
	update();
}

void FfmpegMediaWidget::closeTeletextViewer()
{
	m_teletextOpen = false;
	update();
}

void FfmpegMediaWidget::stepTeletextPage(int delta)
{
	if (m_teletextPages.isEmpty())
		return;
	m_teletextIndex = qBound(0, m_teletextIndex + delta, m_teletextPages.size() - 1);
	update();
}

bool FfmpegMediaWidget::eventFilter(QObject *obj, QEvent *event)
{
	if (event->type() == QEvent::KeyPress && m_teletextOpen) {
		QKeyEvent *keyEvent = static_cast<QKeyEvent *>(event);
		switch (keyEvent->key()) {
		case Qt::Key_Escape:
			closeTeletextViewer();
			return true;
		case Qt::Key_Left:
		case Qt::Key_Up:
			stepTeletextPage(-1);
			return true;
		case Qt::Key_Right:
		case Qt::Key_Down:
			stepTeletextPage(1);
			return true;
		default:
			break;
		}
	}
	return DummyMediaWidget::eventFilter(obj, event);
}

void FfmpegMediaWidget::keyPressEvent(QKeyEvent *event)
{
	if (m_teletextOpen) {
		switch (event->key()) {
		case Qt::Key_Escape:
			closeTeletextViewer();
			break;
		case Qt::Key_Left:
		case Qt::Key_Up:
			stepTeletextPage(-1);
			break;
		case Qt::Key_Right:
		case Qt::Key_Down:
			stepTeletextPage(1);
			break;
		default:
			break;
		}
		return;
	}
	if (event->key() == Qt::Key_T && m_playback &&
	    m_playback->hasTeletext()) {
		openTeletextViewer();
		return;
	}
	DummyMediaWidget::keyPressEvent(event);
}

void FfmpegMediaWidget::mousePressEvent(QMouseEvent *event)
{
	if (m_teletextOpen) {
		/* Walk the cached pages: left for the newer page, right for
		 * the older one. */
		if (event->button() == Qt::LeftButton)
			stepTeletextPage(1);
		else if (event->button() == Qt::RightButton)
			stepTeletextPage(-1);
		return;
	}
	DummyMediaWidget::mousePressEvent(event);
}

void FfmpegMediaWidget::contextMenuEvent(QContextMenuEvent *event)
{
	if (m_teletextOpen) {
		/* The viewer walks pages with the mouse; keep the shared
		 * playback menu out of the way. */
		event->accept();
		return;
	}
	DummyMediaWidget::contextMenuEvent(event);
}

static struct FfmpegBackendRegistrar
{
	FfmpegBackendRegistrar()
	{
		registerMediaBackend(QStringLiteral("ffmpeg"),
				   [](QWidget *parent) -> AbstractMediaWidget *
				   {
					return FfmpegMediaWidget::createFfmpegMediaWidget(parent);
				   });
	}
} ffmpegBackendRegistrar;
