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

#include "../backendregistry.h"

#include <QDebug>

extern "C" {
#include <libavutil/avutil.h>
}

FfmpegMediaWidget::FfmpegMediaWidget(QWidget *parent) : DummyMediaWidget(parent)
{
	qInfo() << "FFmpeg backend selected, libav" << av_version_info();
}

AbstractMediaWidget *FfmpegMediaWidget::createFfmpegMediaWidget(QWidget *parent)
{
	return new FfmpegMediaWidget(parent);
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
