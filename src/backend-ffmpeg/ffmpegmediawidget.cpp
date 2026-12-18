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

#include "../backendregistry.h"
#include "../log.h"

#include <QPainter>
#include <QResizeEvent>

#include <QDebug>

extern "C" {
#include <libavutil/avutil.h>
}

FfmpegMediaWidget::FfmpegMediaWidget(QWidget *parent)
    : DummyMediaWidget(parent)
{
	qInfo() << "FFmpeg backend selected, libav" << av_version_info();

	m_updateTimer = new QTimer(this);
	m_updateTimer->setInterval(500);
	connect(m_updateTimer, &QTimer::timeout, this,
	       &FfmpegMediaWidget::updateTimeDisplay);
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

	const QString path = source.getUrl().toLocalFile();
	if (path.isEmpty()) {
		qCWarning(logMediaWidget) << "FFmpeg backend: unsupported source"
					  << source.getUrl().toString();
		return;
	}

	m_retries = 0;

	const MediaSource::Type sourceType = source.getType();
	startSession(path, sourceType == MediaSource::Dvb);
}

void FfmpegMediaWidget::stop()
{
	stopSession();
	addPendingUpdates(PlaybackStatus | CurrentTotalTime);
}

void FfmpegMediaWidget::setPaused(bool paused)
{
	m_paused.store(paused, std::memory_order_release);
	addPendingUpdates(PlaybackStatus);
}

void FfmpegMediaWidget::startSession(const QString &path, bool live)
{
	m_sessionPath = path;
	m_sessionLive = live;
	m_sessionTimer.start();
	m_firstFrameLogged = false;
	++m_generation;
	m_sessionActive.store(true, std::memory_order_release);
	m_paused.store(false, std::memory_order_release);
	m_currentFrame = QImage();

	qCInfo(logMediaWidget) << "FFmpeg backend: starting"
			   << (live ? "live DVB" : "file")
			   << "session for" << path;

	m_playback = new FfmpegPlayback(this);
	connect(m_playback, &FfmpegPlayback::frameAvailable, this,
		&FfmpegMediaWidget::onFrameAvailable, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::videoSizeChanged, this,
		&FfmpegMediaWidget::onVideoSizeChanged, Qt::QueuedConnection);
	connect(m_playback, &FfmpegPlayback::sessionFinished, this,
		&FfmpegMediaWidget::onSessionFinished, Qt::QueuedConnection);
	m_playback->start(path, m_generation, kOpenDeadlineMs);
	m_updateTimer->start();

	addPendingUpdates(PlaybackStatus);
}

void FfmpegMediaWidget::stopSession()
{
	m_sessionActive.store(false, std::memory_order_release);
	m_updateTimer->stop();
	if (m_playback) {
		m_playback->stop();
		delete m_playback;
		m_playback = nullptr;
	}
}

void FfmpegMediaWidget::onFrameAvailable(quint64 generation)
{
	if (generation != m_generation || m_paused.load(std::memory_order_acquire))
		return;

	QImage frame;
	if (!m_playback || !m_playback->takeLatestFrame(frame))
		return;

	m_currentFrame = std::move(frame);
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

void FfmpegMediaWidget::onSessionFinished(quint64 generation, int status)
{
	if (generation != m_generation)
		return;

	m_sessionActive.store(false, std::memory_order_release);
	m_updateTimer->stop();
	addPendingUpdates(PlaybackStatus | CurrentTotalTime);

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
				startSession(m_sessionPath, m_sessionLive);
		});
	}
}

void FfmpegMediaWidget::updateTimeDisplay()
{
	if (m_sessionActive.load(std::memory_order_acquire))
		addPendingUpdates(CurrentTotalTime);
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
	/* Seeking is not supported by this backend yet */
	seekable = false;
}

void FfmpegMediaWidget::updateVideoSize()
{
	videoSize = m_playback ? m_playback->videoSize() : QSize();
}

void FfmpegMediaWidget::paintEvent(QPaintEvent *)
{
	QPainter painter(this);
	painter.fillRect(rect(), Qt::black);
	if (m_currentFrame.isNull())
		return;

	const QSize scaled = m_currentFrame.size().scaled(size(),
						    Qt::KeepAspectRatio);
	painter.drawImage(QPoint((width() - scaled.width()) / 2,
				 (height() - scaled.height()) / 2),
			  m_currentFrame);
}

void FfmpegMediaWidget::resizeEvent(QResizeEvent *event)
{
	DummyMediaWidget::resizeEvent(event);
	update();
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
