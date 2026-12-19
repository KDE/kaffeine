/*
 * ffmpegaccelerator.h
 *
 * Copyright (C) 2026 Mauro Carvalho Chehab <mchehab+huawei@kernel.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef FFMPEGACCELERATOR_H
#define FFMPEGACCELERATOR_H

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
}

#include <QList>
#include <QString>

#include <memory>
#include <vector>

class FfmpegHardwareAccelerator
{
public:
	explicit FfmpegHardwareAccelerator(QString deviceName);
	virtual ~FfmpegHardwareAccelerator();
	virtual AVHWDeviceType deviceType() const = 0;
	QString name() const;

	virtual bool initialize(QString &error);
	bool supports(const AVCodec *codec) const;
	AVBufferRef *device() const;
	QString deviceName() const { return m_deviceName; }

protected:
	virtual QString label() const = 0;
	QString m_deviceName;
	AVBufferRef *m_device = nullptr;
};

class FfmpegVulkanAccelerator final : public FfmpegHardwareAccelerator
{
public:
	explicit FfmpegVulkanAccelerator(QString deviceName);
	AVHWDeviceType deviceType() const override;
	QString label() const override;
	bool initialize(QString &error) override;
};

class FfmpegVaapiAccelerator final : public FfmpegHardwareAccelerator
{
public:
	explicit FfmpegVaapiAccelerator(QString deviceName);
	AVHWDeviceType deviceType() const override;
	QString label() const override;
};

using FfmpegAcceleratorList =
	std::vector<std::unique_ptr<FfmpegHardwareAccelerator>>;

struct FfmpegGpuInfo
{
	QString pciAddress;
	QString pciId;
	QString renderNode;
	bool displayConnected;
};

QList<FfmpegGpuInfo> ffmpegVideoGpus();
FfmpegAcceleratorList ffmpegHardwareAcceleratorCandidates(
	const QString &gpuSelector);
bool configureFfmpegHardwareContext(AVCodecContext *context,
				    FfmpegAcceleratorList &candidates);

#endif
