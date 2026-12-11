/*
 * Copyright (C) 2026 Kaffeine contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef VLCVIDEOOUTPUT_H
#define VLCVIDEOOUTPUT_H

#include <QImage>
#include <QMutex>
#include <QObject>

#include <atomic>

class VlcVideoOutput : public QObject
{
	Q_OBJECT

public:
	explicit VlcVideoOutput(QObject *parent = nullptr);

	QImage frame() const;
	void clear();
	static QRectF targetRect(const QSizeF &viewport, const QSize &frameSize, const QSize &sourceSize,
				 qreal pixelAspectRatio, qreal forcedAspectRatio, float scale);

	static unsigned setup(void **opaque, char *chroma, unsigned *width, unsigned *height,
			      unsigned *pitches, unsigned *lines);
	static void cleanup(void *opaque);
	static void *lock(void *opaque, void **planes);
	static void display(void *opaque, void *picture);

signals:
	void frameReady();

private:
	struct Buffer;
	void present(const Buffer &buffer);

	mutable QMutex mutex;
	QImage currentFrame;
	std::atomic_bool notificationPending{false};
};

#endif
