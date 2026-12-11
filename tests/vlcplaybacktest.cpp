/*
 * Copyright (C) 2026 Kaffeine contributors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "../src/backend-vlc/vlcvideooutput.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QLoggingCategory>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <vlc/vlc.h>

Q_LOGGING_CATEGORY(logVlc, "test.vlc")

int main(int argc, char **argv)
{
	QCoreApplication app(argc, argv);
	QTemporaryDir directory;
	if (!directory.isValid()) {
		qCritical("Cannot create video fixture directory");
		return 1;
	}

	QFile fixture(directory.filePath("red.y4m"));
	if (!fixture.open(QIODevice::WriteOnly)) {
		qCritical("Cannot create video fixture");
		return 1;
	}
	constexpr int width = 160, height = 96;
	const QByteArray frame = QByteArray(width * height, char(81)) +
				 QByteArray(width * height / 4, char(90)) +
				 QByteArray(width * height / 4, char(240));
	if (fixture.write("YUV4MPEG2 W160 H96 F25:1 Ip A1:1 C420jpeg\n") < 0) {
		qCritical("Cannot write video fixture header");
		return 1;
	}
	for (int i = 0; i < 75; ++i) {
		if (fixture.write("FRAME\n") < 0 || fixture.write(frame) != frame.size()) {
			qCritical("Cannot write video fixture frame");
			return 1;
		}
	}
	fixture.close();

	const char *arguments[] = {"--no-audio", "--no-video-title-show"};
	libvlc_instance_t *vlc = libvlc_new(2, arguments);
	if (vlc == nullptr) {
		qCritical("Cannot create libVLC instance");
		return 1;
	}
	libvlc_media_player_t *player = libvlc_media_player_new(vlc);
	if (player == nullptr) {
		qCritical("Cannot create libVLC player");
		libvlc_release(vlc);
		return 1;
	}
	VlcVideoOutput output;
	libvlc_video_set_callbacks(player, VlcVideoOutput::lock, nullptr,
				   VlcVideoOutput::display, &output);
	libvlc_video_set_format_callbacks(player, VlcVideoOutput::setup, VlcVideoOutput::cleanup);
	libvlc_media_t *media = libvlc_media_new_location(vlc, QUrl::fromLocalFile(fixture.fileName()).toEncoded().constData());
	if (media == nullptr) {
		qCritical("Cannot create libVLC media");
		libvlc_media_player_release(player);
		libvlc_release(vlc);
		return 1;
	}
	libvlc_media_player_set_media(player, media);

	bool success = true;
	for (int i = 0; i < 2; ++i) {
		QEventLoop loop;
		QTimer timer;
		timer.setSingleShot(true);
		QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
		QObject::connect(&output, &VlcVideoOutput::frameReady, &loop, [&]() {
			if (!output.frame().isNull())
				loop.quit();
		});
		if (libvlc_media_player_play(player) != 0) {
			qCritical("Cannot start libVLC playback");
			success = false;
			break;
		}
		timer.start(10000);
		loop.exec();
		const QImage image = output.frame();
		if (image.isNull() || image.size() != QSize(width, height) ||
		    qRed(image.pixel(width / 2, height / 2)) < 180 ||
		    qGreen(image.pixel(width / 2, height / 2)) > 80) {
			qCritical("libVLC did not deliver the expected red video frame");
			success = false;
		}
		libvlc_media_player_stop(player);
		output.clear();
		if (!success)
			break;
	}
	libvlc_media_player_release(player);
	libvlc_media_release(media);
	libvlc_release(vlc);
	return success ? 0 : 1;
}
