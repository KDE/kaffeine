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

class FfmpegMediaWidget : public DummyMediaWidget
{
public:
	explicit FfmpegMediaWidget(QWidget *parent);

	static AbstractMediaWidget *createFfmpegMediaWidget(QWidget *parent);
};

#endif /* FFMPEG_MEDIA_WIDGET_H */
