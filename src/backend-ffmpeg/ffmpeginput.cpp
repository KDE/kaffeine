/*
 * ffmpeginput.cpp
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

#include "ffmpeginput.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>

/* The libcdio indev (audio CD) lives in libavdevice, not libavformat. */
extern "C" {
#include <libavdevice/avdevice.h>
}

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

/* Poll interval while waiting for the producer */
static constexpr int kPollTimeoutMs = 100;

/* Wait time  between polls while a FIFO still has no writer at all */
static constexpr int kNoProducerSleepUs = 20 * 1000;

/* AVIO buffer: big enough to contain a few MPEG-TS packets. */
static constexpr int kBufferSize = 64 * 1024;

FfmpegInput::FfmpegInput() = default;

FfmpegInput::~FfmpegInput()
{
	release();
}

bool FfmpegInput::isFifo(const std::string &path)
{
	struct stat st;
	return ::stat(path.c_str(), &st) == 0 && S_ISFIFO(st.st_mode);
}

int64_t FfmpegInput::steadyMs()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

int FfmpegInput::readCallback(void *opaque, uint8_t *buffer, int size)
{
	FfmpegInput *self = static_cast<FfmpegInput *>(opaque);

	while(1) {
		if (self->m_cancelled.load(std::memory_order_acquire))
			return AVERROR_EXIT;

		const int deadline = self->m_deadlineMs.load(std::memory_order_relaxed);
		if (deadline > 0 &&
		    steadyMs() - self->m_startMs.load(std::memory_order_relaxed) >= deadline) {
			self->m_deadlineExpired.store(true, std::memory_order_relaxed);
			return AVERROR_EOF;
		}

		const ssize_t n = ::read(self->m_fd, buffer, size);
		if (n > 0) {
			self->m_sawData.store(true, std::memory_order_relaxed);
			return static_cast<int>(n);
		}

		if (n < 0) {
			if (errno == EINTR)
				continue;

			if (errno == EAGAIN) {
				struct pollfd pfd;

				pfd.fd = self->m_fd;
				pfd.events = POLLIN;
				pfd.revents = 0;
				::poll(&pfd, 1, kPollTimeoutMs);

				continue;
			}

			return AVERROR(errno);
		}

		if (!self->m_isFifo || self->m_sawData.load(std::memory_order_relaxed))
			return 0;

		::usleep(kNoProducerSleepUs);
	}
}

int FfmpegInput::interruptCallback(void *opaque)
{
	FfmpegInput *self = static_cast<FfmpegInput *>(opaque);

	if (self->m_cancelled.load(std::memory_order_acquire))
		return 1;

	const int deadline = self->m_deadlineMs.load(std::memory_order_relaxed);
	if (deadline > 0 &&
	    steadyMs() - self->m_startMs.load(std::memory_order_relaxed) >= deadline) {
		self->m_deadlineExpired.store(true, std::memory_order_relaxed);
		return 1;
	}

	return 0;
}

void FfmpegInput::cancel()
{
	m_cancelled.store(true, std::memory_order_release);
}

void FfmpegInput::release()
{
	if (m_format) {
		avformat_close_input(&m_format);
	}
	if (m_io) {
		/*
		 * libavformat may have replaced the buffer we passed to
		 * avio_alloc_context() during probing.
		 * Free the one the context currently holds, then the context.
		 */
		av_free(m_io->buffer);
		m_io->buffer = nullptr;
		avio_context_free(&m_io);
	}
	m_buffer = nullptr;
	if (m_fd >= 0) {
		::close(m_fd);
		m_fd = -1;
	}
	m_format = nullptr;
}

FfmpegInput::Status FfmpegInput::openFifo(const std::string &path,
					  uint64_t analyzeBytes, int deadlineMs)
{
	m_fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (m_fd < 0) {
		if (errno == EACCES || errno == EPERM)
			return Status::PermissionDenied;
		return Status::NotFound;
	}

	m_startMs.store(steadyMs(), std::memory_order_relaxed);
	m_deadlineMs.store(deadlineMs, std::memory_order_relaxed);
	m_deadlineExpired.store(false, std::memory_order_relaxed);
	m_sawData.store(false, std::memory_order_relaxed);
	m_isFifo = true;

	m_buffer = static_cast<uint8_t *>(av_malloc(kBufferSize));
	if (!m_buffer)
		return Status::Error;

	m_io = avio_alloc_context(m_buffer, kBufferSize, 0, this,
				  &FfmpegInput::readCallback, nullptr, nullptr);
	if (!m_io)
		return Status::Error;

	AVFormatContext *format = avformat_alloc_context();
	if (!format)
		return Status::Error;

	format->pb = m_io;
	format->flags |= AVFMT_FLAG_CUSTOM_IO;
	format->probesize = static_cast<int64_t>(analyzeBytes);
	format->max_analyze_duration = deadlineMs * 1000LL;
	format->interrupt_callback.callback = &FfmpegInput::interruptCallback;
	format->interrupt_callback.opaque = this;

	const int ret = avformat_open_input(&format, nullptr,
					    av_find_input_format("mpegts"), nullptr);
	if (m_deadlineExpired.load(std::memory_order_relaxed)) {
		/*
		 * Even with the deadline expired, libavformat may still report
		 * success for a stream-less probe of a producer-less FIFO.
		 * Honour the deadline and let the caller retry once a
		 * producer appears.
		 */
		avformat_close_input(&format);
		return Status::ProbeDeadline;
	}
	if (ret < 0) {
		avformat_close_input(&format);
		return Status::Error;
	}

	/*
	 * Disarm the deadline, so that a successfully opened live session
	 * is not terminated by the deadline in the read/interrupt callbacks
	 * after probing.
	 */
	m_deadlineMs.store(0, std::memory_order_relaxed);
	m_format = format;
	return Status::Ok;
}

FfmpegInput::Status FfmpegInput::openFile(const std::string &path,
					  uint64_t analyzeBytes, int deadlineMs,
					  const char *forcedFormat)
{
	m_startMs.store(steadyMs(), std::memory_order_relaxed);
	m_deadlineMs.store(deadlineMs, std::memory_order_relaxed);
	m_deadlineExpired.store(false, std::memory_order_relaxed);
	m_sawData.store(false, std::memory_order_relaxed);
	m_isFifo = false;

	AVFormatContext *format = avformat_alloc_context();
	if (!format)
		return Status::Error;

	format->probesize = static_cast<int64_t>(analyzeBytes);
	format->max_analyze_duration = deadlineMs * 1000LL;
	format->interrupt_callback.callback = &FfmpegInput::interruptCallback;
	format->interrupt_callback.opaque = this;

	const AVInputFormat *demuxer = nullptr;
	if (forcedFormat) {
		demuxer = av_find_input_format(forcedFormat);
		if (!demuxer)
			return Status::Error;
	}

	const int ret = avformat_open_input(&format, path.c_str(), demuxer,
									    nullptr);
	if (m_deadlineExpired.load(std::memory_order_relaxed)) {
		/*
		 * The open budget expired. libavformat may still report
		 * success for a stream-less probe of a producer-less FIFO,
		 * so honour the deadline and let the caller retry once a
		 * producer appears.
		 */
		avformat_close_input(&format);
		return Status::ProbeDeadline;
	}
	if (ret < 0) {
		avformat_close_input(&format);
		return Status::Error;
	}

	/* Disarm the probe budget: it bounds open() only. */
	m_deadlineMs.store(0, std::memory_order_relaxed);
	m_format = format;
	return Status::Ok;
}

FfmpegInput::Status FfmpegInput::open(const std::string &path,
				      uint64_t analyzeBytes, int deadlineMs,
				      const char *forcedFormat)
{
	release();

	if (forcedFormat) {
		/*
		 * The libcdio indev (audio CD) is registered by
		 * libavdevice, not by libavformat: register all device
		 * formats once, lazily, before looking the name up.
		 */
		static std::once_flag s_devicesRegistered;
		std::call_once(s_devicesRegistered, avdevice_register_all);
	}

	struct stat st;
	if (::stat(path.c_str(), &st) != 0) {
		/*
		 * Remote URLs (http://, rtp://, …) have no local inode;
		 * libavformat opens them with the matching protocol handler.
		 */
		if (path.find("://") != std::string::npos)
			return openFile(path, analyzeBytes, deadlineMs,
					    forcedFormat);
		return Status::NotFound;
	}

	/*
	 * A pinned demuxer means the source is known up front: optical
	 * media arrive as block devices or VIDEO_TS directories, which
	 * the FIFO/file type gate below would reject.
	 */
	if (forcedFormat)
		return openFile(path, analyzeBytes, deadlineMs, forcedFormat);

	if (!S_ISFIFO(st.st_mode) && !S_ISREG(st.st_mode))
		return Status::NotFifo;

	if (S_ISFIFO(st.st_mode))
		return openFifo(path, analyzeBytes, deadlineMs);
	return openFile(path, analyzeBytes, deadlineMs, nullptr);
}

int FfmpegInput::readPacket(AVPacket *packet)
{
	if (!m_format)
		return AVERROR_EOF;

	return av_read_frame(m_format, packet);
}
