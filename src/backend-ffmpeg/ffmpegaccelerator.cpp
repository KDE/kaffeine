/*
 * ffmpegaccelerator.cpp
 *
 * Copyright (C) 2026 Mauro Carvalho Chehab <mchehab+huawei@kernel.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "ffmpegaccelerator.h"

#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QHash>

#include <algorithm>
#include <filesystem>

#include <cstring>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/pixdesc.h>
#if __has_include(<libavutil/hwcontext_vulkan.h>) && \
	__has_include(<vulkan/vulkan.h>)
#include <libavutil/hwcontext_vulkan.h>
#define KAFFEINE_HAS_VULKAN_DEVICE_EXTENSIONS 1
#endif
}

FfmpegHardwareAccelerator::FfmpegHardwareAccelerator(QString deviceName)
	:m_deviceName(std::move(deviceName))
{
}

FfmpegHardwareAccelerator::~FfmpegHardwareAccelerator()
{
	av_buffer_unref(&m_device);
}

QString FfmpegHardwareAccelerator::name() const
{
	if (m_deviceName.isEmpty())
		return label();
	return QStringLiteral("%1 (%2)").arg(label(),
					      QFileInfo(m_deviceName).fileName());
}

bool FfmpegHardwareAccelerator::initialize(QString &error)
{
	const QByteArray name = m_deviceName.toLocal8Bit();
	const char *device = name.isEmpty() ? nullptr : name.constData();
	const int ret = av_hwdevice_ctx_create(&m_device, deviceType(), device,
					       nullptr, 0);
	if (ret >= 0)
		return true;

	char message[AV_ERROR_MAX_STRING_SIZE] = {};
	av_strerror(ret, message, sizeof(message));
	error = QString::fromLocal8Bit(message);
	return false;
}

bool FfmpegHardwareAccelerator::supports(const AVCodec *codec) const
{
	for (int i = 0;; ++i) {
		const AVCodecHWConfig *config = avcodec_get_hw_config(codec, i);
		if (!config)
			return false;
		if (config->device_type == deviceType() &&
		    (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
			return true;
	}
}

AVBufferRef *FfmpegHardwareAccelerator::device() const
{
	return m_device;
}

static AVPixelFormat selectHardwareFormat(AVCodecContext *context,
					 const AVPixelFormat *formats)
{
	auto *candidates = static_cast<FfmpegAcceleratorList *>(context->opaque);
	if (candidates) {
		for (const auto &candidate : *candidates) {
			if (!candidate->device() || !candidate->supports(context->codec))
				continue;
			for (int i = 0;; ++i) {
				const AVCodecHWConfig *config =
					avcodec_get_hw_config(context->codec, i);
				if (!config)
					break;
				if (config->device_type != candidate->deviceType() ||
				    !(config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX))
					continue;
				for (const AVPixelFormat *format = formats;
				     *format != AV_PIX_FMT_NONE; ++format) {
					if (*format != config->pix_fmt)
						continue;
					AVBufferRef *device = av_buffer_ref(candidate->device());
					if (!device)
						continue;
					av_buffer_unref(&context->hw_device_ctx);
					context->hw_device_ctx = device;
					return *format;
				}
			}
		}
	}

	for (const AVPixelFormat *format = formats;
	     *format != AV_PIX_FMT_NONE; ++format) {
		const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(*format);
		if (descriptor && !(descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL)) {
			av_buffer_unref(&context->hw_device_ctx);
			return *format;
		}
	}

	qWarning() << "FFmpeg backend: no compatible hardware or software pixel format";
	return AV_PIX_FMT_NONE;
}

bool configureFfmpegHardwareContext(AVCodecContext *context,
				    FfmpegAcceleratorList &candidates)
{
	for (const auto &candidate : candidates) {
		if (!candidate->device() || !candidate->supports(context->codec))
			continue;
		context->hw_device_ctx = av_buffer_ref(candidate->device());
		if (!context->hw_device_ctx)
			continue;
		context->get_format = selectHardwareFormat;
		context->opaque = &candidates;
		return true;
	}
	return false;
}

AVHWDeviceType FfmpegVulkanAccelerator::deviceType() const
{
	return AV_HWDEVICE_TYPE_VULKAN;
}

FfmpegVulkanAccelerator::FfmpegVulkanAccelerator(QString deviceName)
	:FfmpegHardwareAccelerator(std::move(deviceName))
{
}

QString FfmpegVulkanAccelerator::label() const
{
	return QStringLiteral("Vulkan");
}

bool FfmpegVulkanAccelerator::initialize(QString &error)
{
	if (!FfmpegHardwareAccelerator::initialize(error))
		return false;

#ifdef KAFFEINE_HAS_VULKAN_DEVICE_EXTENSIONS
	const auto *deviceContext =
		reinterpret_cast<const AVHWDeviceContext *>(m_device->data);
	const auto *vulkanContext = deviceContext
		? static_cast<const AVVulkanDeviceContext *>(deviceContext->hwctx)
		: nullptr;
	bool decodeQueueEnabled = false;
	if (vulkanContext) {
		for (int i = 0; i < vulkanContext->nb_enabled_dev_extensions; ++i) {
			if (std::strcmp(vulkanContext->enabled_dev_extensions[i],
					"VK_KHR_video_decode_queue") == 0) {
				decodeQueueEnabled = true;
				break;
			}
		}
	}
	if (!decodeQueueEnabled) {
		error = QStringLiteral("device does not enable VK_KHR_video_decode_queue");
		av_buffer_unref(&m_device);
		return false;
	}
#endif

	return true;
}

AVHWDeviceType FfmpegVaapiAccelerator::deviceType() const
{
	return AV_HWDEVICE_TYPE_VAAPI;
}

FfmpegVaapiAccelerator::FfmpegVaapiAccelerator(QString deviceName)
	:FfmpegHardwareAccelerator(std::move(deviceName))
{
}

QString FfmpegVaapiAccelerator::label() const
{
	return QStringLiteral("VAAPI");
}

static bool isHexDigit(QChar ch)
{
	return ch.isDigit() || (ch >= 'a' && ch <= 'f') ||
	       (ch >= 'A' && ch <= 'F');
}

static bool isPciAddress(const QString &text)
{
	return text.size() == 12 && text.at(4) == ':' && text.at(7) == ':' &&
	       text.at(10) == '.' && isHexDigit(text.at(0)) &&
	       isHexDigit(text.at(1)) && isHexDigit(text.at(2)) &&
	       isHexDigit(text.at(3)) && isHexDigit(text.at(5)) &&
	       isHexDigit(text.at(6)) && isHexDigit(text.at(8)) &&
	       isHexDigit(text.at(9)) && isHexDigit(text.at(11));
}

static QString pciAddressFromCanonicalPath(const QString &path)
{
	for (const QString &part : path.split('/', Qt::SkipEmptyParts)) {
		if (isPciAddress(part))
			return part;
	}
	return {};
}

QList<FfmpegGpuInfo> ffmpegVideoGpus()
{
	QList<FfmpegGpuInfo> gpus;
	const QString drmPath = QStringLiteral("/sys/class/drm");
	if (!std::filesystem::exists(drmPath.toStdString()))
		return gpus;

	/* Map each PCI address to its DRM render node. */
	QHash<QString, QString> renderNodes;
	for (const auto &entry :
	     std::filesystem::directory_iterator(drmPath.toStdString())) {
		const QString name =
		    QString::fromLocal8Bit(entry.path().filename().c_str());
		if (!name.startsWith("renderD"))
			continue;
		const QString pciAddress = pciAddressFromCanonicalPath(
			QString::fromLocal8Bit(
			    std::filesystem::canonical(entry.path()).c_str()));
		if (!pciAddress.isEmpty())
			renderNodes.insert(pciAddress,
					    QStringLiteral("/dev/dri/") + name);
	}

	for (const auto &entry :
	     std::filesystem::directory_iterator(drmPath.toStdString())) {
		const QString name =
		    QString::fromLocal8Bit(entry.path().filename().c_str());
		const QString suffix = name.mid(4);
		if (!name.startsWith("card") || suffix.isEmpty() ||
		    !std::all_of(suffix.begin(), suffix.end(),
				   [](QChar ch) { return ch.isDigit(); }))
			continue;
		const QString pciAddress = pciAddressFromCanonicalPath(
			QString::fromLocal8Bit(
			    std::filesystem::canonical(entry.path()).c_str()));
		if (pciAddress.isEmpty() || !renderNodes.contains(pciAddress))
			continue;

		bool displayConnected = false;
		for (const auto &slot :
		     std::filesystem::directory_iterator(drmPath.toStdString())) {
			const QString slotName =
			    QString::fromLocal8Bit(
				    slot.path().filename().c_str());
			if (!slotName.startsWith(name + "-"))
				continue;
			QFile status(QString::fromLocal8Bit(
				    (slot.path().string() + "/status").c_str()));
			if (status.open(QIODevice::ReadOnly) &&
			    status.readLine().trimmed() == "connected")
				displayConnected = true;
		}

		QString pciId;
		for (const char *file : {"vendor", "device"}) {
			QFile value(QStringLiteral("/sys/bus/pci/devices/%1/%2")
				       .arg(pciAddress, QLatin1String(file)));
			if (!value.open(QIODevice::ReadOnly))
				break;
			QString text = QString::fromLocal8Bit(value.readAll())
				       .trimmed()
				       .toLower();
			if (text.startsWith("0x"))
				text = text.mid(2);
			if (pciId.isEmpty())
				pciId = text;
			else
				pciId += ':' + text;
		}

		gpus.append(FfmpegGpuInfo{pciAddress, pciId,
					   renderNodes.value(pciAddress),
					   displayConnected});
	}

	std::stable_sort(gpus.begin(), gpus.end(),
			 [](const FfmpegGpuInfo &left, const FfmpegGpuInfo &right) {
				 if (left.displayConnected != right.displayConnected)
					 return left.displayConnected;
				 return left.pciAddress < right.pciAddress;
			 });
	return gpus;
}

FfmpegAcceleratorList ffmpegHardwareAcceleratorCandidates(
	const QString &gpuSelector)
{
	FfmpegAcceleratorList candidates;
	if (gpuSelector == QLatin1String("none"))
		return candidates;

	const QList<FfmpegGpuInfo> gpus = ffmpegVideoGpus();
	QStringList selected;
	if (gpuSelector.isEmpty()) {
		for (const FfmpegGpuInfo &gpu : gpus)
			selected << gpu.renderNode;
	} else if (gpuSelector.startsWith("GPU")) {
		bool ok = false;
		const int index = gpuSelector.mid(3).toInt(&ok);
		if (ok && index >= 0 && index < gpus.size()) {
			selected << gpus.at(index).renderNode;
		} else {
			qWarning() << "FFmpeg backend: unknown" << gpuSelector
				   << "value for KAFFEINE_FFMPEG_GPU;"
				   << "using the display-first GPU order";
			for (const FfmpegGpuInfo &gpu : gpus)
				selected << gpu.renderNode;
		}
	} else {
		const QString wanted =
		    gpuSelector.trimmed().toLower().remove(QLatin1String("0x"));
		for (const FfmpegGpuInfo &gpu : gpus) {
			if (gpu.pciAddress.toLower() != wanted && gpu.pciId != wanted)
				continue;
			selected << gpu.renderNode;
			break;
		}
		if (selected.isEmpty()) {
			qWarning() << "FFmpeg backend: unknown" << gpuSelector
				   << "value for KAFFEINE_FFMPEG_GPU;"
				   << "using the display-first GPU order";
			for (const FfmpegGpuInfo &gpu : gpus)
				selected << gpu.renderNode;
		}
	}

	if (selected.isEmpty()) {
		/* No usable GPU information: let FFmpeg pick its default device. */
		candidates.emplace_back(
		    std::make_unique<FfmpegVulkanAccelerator>(QString()));
		candidates.emplace_back(
		    std::make_unique<FfmpegVaapiAccelerator>(QString()));
		return candidates;
	}

	for (const QString &renderNode : selected) {
		candidates.emplace_back(
		    std::make_unique<FfmpegVulkanAccelerator>(renderNode));
		candidates.emplace_back(
		    std::make_unique<FfmpegVaapiAccelerator>(renderNode));
	}
	return candidates;
}
