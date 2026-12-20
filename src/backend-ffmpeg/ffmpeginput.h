/*
 * ffmpeginput.h- cancellable input source for the FFmpeg backend.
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

#ifndef FFMPEGINPUT_H
#define FFMPEGINPUT_H

#include <atomic>
#include <cstdint>
#include <string>

extern "C" {
#include <libavformat/avformat.h>
}

/*
 * All members are thread-safe with the exception of open()/close(),
 * which must not run concurrently with reads on the same instance.
 */
class FfmpegInput
{
public:
	enum class Status {
		Ok,               /* opened and ready to read packets */
		NotFound,         /* the path does not exist */
		NotFifo,          /* the path is neither a FIFO nor a file */
		PermissionDenied, /* the FIFO or file cannot be opened */
		ProbeDeadline,    /* probing exceeded the wall-clock deadline */
		Error             /* any other demuxer failure */
	};

	FfmpegInput();
	~FfmpegInput();

	FfmpegInput(const FfmpegInput &) = delete;
	FfmpegInput &operator=(const FfmpegInput &) = delete;

	/*
	 * Opens `path`. `analyzeBytes` caps the probe size and
	 * `deadlineMs` the wall-clock time spent probing; pass a
	 * deadline well below the 15 s first-paint budget when opening
	 * from a worker thread. Without `forcedFormat` the demuxer is
	 * autodetected; with one it is pinned to that demuxer's short
	 * name (e.g. "dvdvideo") and block devices and directories are
	 * accepted as well, as optical media arrive on those.
	 */
	Status open(const std::string &path, uint64_t analyzeBytes,
		    int deadlineMs, const char *forcedFormat = nullptr);

	/*
	 * Reads one packet. Returns AVERROR_EOF once the source terminated
	 * and AVERROR_EXIT once cancel() was called.
	 */
	int readPacket(AVPacket *packet);

	/* Wakes up a blocked open()/readPacket(). */
	void cancel();

	bool isOpen() const { return m_format != nullptr; }

	AVFormatContext *format() const { return m_format; }

	static bool isFifo(const std::string &path);

private:
	static int readCallback(void *opaque, uint8_t *buffer, int size);
	static int interruptCallback(void *opaque);

	Status openFifo(const std::string &path, uint64_t analyzeBytes, int deadlineMs);
	Status openFile(const std::string &path, uint64_t analyzeBytes,
		    int deadlineMs, const char *forcedFormat = nullptr);
	void release();

	static int64_t steadyMs();

	AVFormatContext *m_format = nullptr;
	AVIOContext *m_io = nullptr;
	uint8_t *m_buffer = nullptr;
	int m_fd = -1;

	std::atomic<bool> m_cancelled{false};
	std::atomic<bool> m_deadlineExpired{false};
	std::atomic<int64_t> m_startMs{0};
	std::atomic<int> m_deadlineMs{0};

	/*
	 * m_sawData distinguishes "no producer yet" (Linux read() on an
	 * empty FIFO returns 0) from a real EOF after the producer closed
	 * the pipe. m_isFifo selects the FIFO wait semantics.
	 */
	bool m_isFifo = false;
	std::atomic<bool> m_sawData{false};
};

#endif /* FFMPEGINPUT_H */
