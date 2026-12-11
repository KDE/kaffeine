/*
 * Copyright (C) 2026 Kaffeine contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "vlcvideooutput.h"

#include "../log.h"

#include <QMetaObject>
#include <QMutexLocker>

#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

struct VlcVideoOutput::Buffer
{
	VlcVideoOutput *output;
	std::unique_ptr<unsigned char[]> allocation;
	unsigned char *pixels;
	unsigned width;
	unsigned height;
	unsigned pitch;
};

VlcVideoOutput::VlcVideoOutput(QObject *parent) : QObject(parent)
{
}

QImage VlcVideoOutput::frame() const
{
	QMutexLocker locker(&mutex);
	return currentFrame;
}

void VlcVideoOutput::clear()
{
	QMutexLocker locker(&mutex);
	currentFrame = QImage();
}

QRectF VlcVideoOutput::targetRect(const QSizeF &viewport, const QSize &frameSize,
				  const QSize &sourceSize, qreal pixelAspectRatio,
				  qreal forcedAspectRatio, float scale)
{
	const QSize size = sourceSize.isValid() && !sourceSize.isEmpty() ? sourceSize : frameSize;
	const qreal ratio = forcedAspectRatio > 0.0 ? forcedAspectRatio :
			    qreal(size.width()) * pixelAspectRatio / size.height();
	QSizeF target;
	if (scale > 0.0) {
		target = QSizeF(size.height() * ratio * scale, size.height() * scale);
	} else {
		target = QSizeF(viewport.width(), viewport.width() / ratio);
		if (target.height() > viewport.height())
			target = QSizeF(viewport.height() * ratio, viewport.height());
	}
	return QRectF((viewport.width() - target.width()) / 2.0,
		      (viewport.height() - target.height()) / 2.0, target.width(), target.height());
}

unsigned VlcVideoOutput::setup(void **opaque, char *chroma, unsigned *width, unsigned *height,
			       unsigned *pitches, unsigned *lines)
{
	// Bound memory use and arithmetic before adding alignment padding.
	constexpr unsigned maxDimension = 8192;
	if (*width == 0 || *height == 0 || *width > maxDimension || *height > maxDimension) {
		qCWarning(logVlc, "Unsupported video frame size %ux%u", *width, *height);
		return 0;
	}

	const unsigned pitch = (*width * 4 + 31) & ~31U;
	const unsigned lineCount = (*height + 31) & ~31U;
	const size_t size = size_t(pitch) * lineCount;
	std::unique_ptr<Buffer> buffer(new (std::nothrow) Buffer);
	if (!buffer) {
		qCWarning(logVlc, "Cannot allocate video buffer descriptor");
		return 0;
	}
	buffer->allocation.reset(new (std::nothrow) unsigned char[size + 31]);
	if (!buffer->allocation) {
		qCWarning(logVlc, "Cannot allocate %zu bytes for video frame", size);
		return 0;
	}

	const uintptr_t address = reinterpret_cast<uintptr_t>(buffer->allocation.get());
	buffer->pixels = reinterpret_cast<unsigned char *>((address + 31) & ~uintptr_t(31));
	buffer->output = static_cast<VlcVideoOutput *>(*opaque);
	buffer->width = *width;
	buffer->height = *height;
	buffer->pitch = pitch;
	std::memcpy(chroma, "RV32", 4);
	pitches[0] = pitch;
	lines[0] = lineCount;
	*opaque = buffer.release();
	qCDebug(logVlc, "Wayland frame buffer: %ux%u, pitch %u", *width, *height, pitch);
	return 1;
}

void VlcVideoOutput::cleanup(void *opaque)
{
	delete static_cast<Buffer *>(opaque);
}

void *VlcVideoOutput::lock(void *opaque, void **planes)
{
	Buffer *buffer = static_cast<Buffer *>(opaque);
	planes[0] = buffer->pixels;
	return buffer;
}

void VlcVideoOutput::display(void *opaque, void *picture)
{
	Q_UNUSED(picture)
	Buffer *buffer = static_cast<Buffer *>(opaque);
	buffer->output->present(*buffer);
}

void VlcVideoOutput::present(const Buffer &buffer)
{
	// VLC reuses its buffer; the GUI must retain an independent snapshot.
	const QImage view(buffer.pixels, int(buffer.width), int(buffer.height),
			  int(buffer.pitch), QImage::Format_RGB32);
	QImage copy = view.copy();
	if (copy.isNull()) {
		qCWarning(logVlc, "Cannot copy video frame for display");
		return;
	}

	{
		QMutexLocker locker(&mutex);
		currentFrame = std::move(copy);
	}

	if (!notificationPending.exchange(true)) {
		QMetaObject::invokeMethod(this, [this]() {
			notificationPending.store(false);
			emit frameReady();
		}, Qt::QueuedConnection);
	}
}
