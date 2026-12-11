/*
 * Copyright (C) 2026 Kaffeine contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "../src/backend-vlc/vlcvideooutput.h"

#include <QCoreApplication>
#include <QLoggingCategory>

#include <cstdint>
#include <cstring>
#include <thread>

Q_LOGGING_CATEGORY(logVlc, "test.vlc")

static bool check(bool condition, const char *message)
{
	if (!condition)
		qCritical("%s", message);
	return condition;
}

int main(int argc, char **argv)
{
	QCoreApplication app(argc, argv);
	VlcVideoOutput output;
	int notifications = 0;
	QObject::connect(&output, &VlcVideoOutput::frameReady, &app, [&]() { ++notifications; });

	const QRectF fit = VlcVideoOutput::targetRect(QSizeF(1024, 768), QSize(320, 192),
						     QSize(320, 180), 1.0, 0.0, 0.0);
	const QRectF forced = VlcVideoOutput::targetRect(QSizeF(1024, 768), QSize(320, 192),
							QSize(320, 180), 1.0, 4.0 / 3.0, 0.0);
	const QRectF scaled = VlcVideoOutput::targetRect(QSizeF(1024, 768), QSize(320, 192),
							QSize(320, 180), 1.0, 0.0, 1.0);
	const QRectF anamorphic = VlcVideoOutput::targetRect(QSizeF(1024, 768), QSize(720, 576),
							    QSize(720, 576), 16.0 / 15.0, 0.0, 0.0);
	if (!check(fit == QRectF(0, 96, 1024, 576), "visible aspect ratio was not preserved") ||
	    !check(forced == QRectF(0, 0, 1024, 768), "forced aspect ratio was not respected") ||
	    !check(scaled == QRectF(352, 294, 320, 180), "native-size scaling was not respected") ||
	    !check(qFuzzyCompare(anamorphic.width(), 1024.0) &&
		   qFuzzyCompare(anamorphic.height(), 768.0), "pixel aspect ratio was not respected"))
		return 1;

	char chroma[4] = {};
	unsigned width = 0, height = 2, pitches[4] = {}, lines[4] = {};
	void *opaque = &output;
	if (!check(VlcVideoOutput::setup(&opaque, chroma, &width, &height, pitches, lines) == 0,
		   "zero width was accepted"))
		return 1;
	width = 8193;
	if (!check(VlcVideoOutput::setup(&opaque, chroma, &width, &height, pitches, lines) == 0,
		   "oversized frame was accepted"))
		return 1;

	width = 3;
	if (!check(VlcVideoOutput::setup(&opaque, chroma, &width, &height, pitches, lines) == 1,
		   "valid frame was rejected") ||
	    !check(std::memcmp(chroma, "RV32", 4) == 0, "wrong frame format") ||
	    !check(pitches[0] == 32 && lines[0] == 32, "wrong buffer alignment"))
		return 1;

	void *planes[4] = {};
	void *picture = VlcVideoOutput::lock(opaque, planes);
	if (!check(reinterpret_cast<uintptr_t>(planes[0]) % 32 == 0, "unaligned frame buffer"))
		return 1;
	std::memset(planes[0], 0, size_t(pitches[0]) * lines[0]);
	auto *row = static_cast<QRgb *>(planes[0]);
	row[0] = qRgb(255, 0, 0);
	row[1] = qRgb(0, 255, 0);
	row[2] = qRgb(0, 0, 255);

	std::thread producer([&]() {
		VlcVideoOutput::display(opaque, picture);
		row[0] = qRgb(0, 0, 255);
		VlcVideoOutput::display(opaque, picture);
	});
	producer.join();
	QCoreApplication::processEvents();
	QImage frame = output.frame();
	if (!check(notifications == 1, "frame notifications were not coalesced") ||
	    !check(frame.size() == QSize(3, 2), "wrong frame size") ||
	    !check(frame.pixel(0, 0) == qRgb(0, 0, 255), "latest frame was not presented"))
		return 1;

	row[0] = qRgb(255, 0, 0);
	VlcVideoOutput::display(opaque, picture);
	VlcVideoOutput::cleanup(opaque);
	QCoreApplication::processEvents();
	if (!check(notifications == 2, "subsequent frame notification was lost") ||
	    !check(frame.pixel(0, 0) == qRgb(0, 0, 255), "displayed snapshot was overwritten") ||
	    !check(output.frame().pixel(0, 0) == qRgb(255, 0, 0), "buffer cleanup invalidated frame"))
		return 1;
	output.clear();
	return check(output.frame().isNull(), "clear did not remove the frame") ? 0 : 1;
}
