/*
 * ffmpegaudio.h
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

#ifndef FFMPEGAUDIO_H
#define FFMPEGAUDIO_H

#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <cstdint>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
}

/* The ALSA handle stays opaque here so the unit tests do not need the
 * full ALSA headers; the implementation includes them.  The tag must
 * match the one alsa/pcm.h typedefs, or the declarations conflict. */
struct _snd_pcm;
typedef struct _snd_pcm snd_pcm_t;

/*
 * Audio output for the FFmpeg backend.
 *
 * Owns the ALSA PCM sink, the swresample resampler that converts the
 * decoded audio into the negotiated S16 PCM, the software volume/mute
 * stage and the audio master clock.  Volume follows the range used by
 * the AbstractMediaWidget interface ([0 - 200], 100 = unity) and is
 * applied as software gain with clipping protection; mute zeroes the
 * samples but keeps writing them so the timing does not drift.
 *
 * The output format is negotiated against the source stream: the
 * channel count falls back from the source layout and the rate from
 * the source rate, each tried against what the device accepts.
 *
 * The pure functions below (negotiateRate, negotiateChannels,
 * positionUs, applyGain) carry no I/O or ALSA state, which keeps them
 * unit testable without any audio hardware.
 */
class FfmpegAudio
{
public:
	enum class OpenResult {
		Ok,           /* the sink is ready to accept frames */
		NoDevice,     /* the ALSA device name cannot be opened */
		Unsupported,  /* the negotiated format is not possible */
		Error         /* any other ALSA failure */
	};

	/*
	 * Picks `sourceRate` from `supported` when possible, otherwise the
	 * closest supported rate (ties resolved by the first candidate).
	 */
	static int negotiateRate(int sourceRate, const QVector<int> &supported);

	/*
	 * Clamps `sourceChannels` into [1, maxChannels]; a non-positive
	 * `maxChannels` means "no upper limit".
	 */
	static int negotiateChannels(int sourceChannels, int maxChannels);

	/*
	 * Audio master clock in microseconds: the position of the sample
	 * currently reaching the speakers, i.e. the submitted frames minus
	 * the frames still buffered by the device.
	 */
	static qint64 positionUs(qint64 basePtsUs, qint64 writtenFrames,
				qint64 delayFrames, int sampleRate);

	/*
	 * Scales `count` samples in place by `gain` with clipping to the
	 * int16 range.  A gain of 1.0 leaves the buffer untouched.
	 */
	static void applyGain(int16_t *samples, size_t count, double gain);

	/*
	 * Playback PCM device names known to ALSA ("default" first).  An
	 * empty list means the enumeration found nothing usable and the
	 * caller should fall back to "default".
	 */
	static QStringList deviceNames();

	FfmpegAudio();
	~FfmpegAudio();

	FfmpegAudio(const FfmpegAudio &) = delete;
	FfmpegAudio &operator=(const FfmpegAudio &) = delete;

	/*
	 * Opens `device` and negotiates the output format against
	 * `source`.  On failure the sink stays closed and the caller may
	 * keep the video running on its own clock.
	 */
	OpenResult open(const QString &device, const AVCodecParameters *source);
	void close(bool drain = true);

	/*
	 * Pauses or unpauses the sink.  Pausing drops the queued PCM when
	 * the hardware does not support pause, so closing a paused sink
	 * never drains forever.
	 */
	void setPaused(bool paused);
	bool isOpen() const
	{
		return m_pcm != nullptr;
	}

	/*
	 * Resamples `frame` (whose presentation time in microseconds is
	 * `ptsUs`, or AV_NOPTS_VALUE when unknown) and writes it to the
	 * sink.  Returns false when the sink rejected the data; the clock
	 * keeps its last position in that case.
	 */
	bool writeFrame(const AVFrame *frame, qint64 ptsUs);

	/* True once the sink has given up on this session: writes are
	 * rejected and the caller should fall back to video-only. */
	bool sinkDisabled() const;

	/* Presentation time (in AV_TIME_BASE units) of the frame that
	 * anchored the clock, or AV_NOPTS_VALUE before the first
	 * anchored frame. */
	qint64 anchorPtsUs() const;

	/* Audio master clock in microseconds, anchored at the first frame. */
	qint64 positionUs() const;
	qint64 positionMs() const;

	/* Volume is [0 - 200] with 100 = unity; values are clamped. */
	void setVolume(int volume);
	int volume() const;

	void setMuted(bool muted);
	bool muted() const;

	int sampleRate() const
	{
		return m_sampleRate;
	}
	int channels() const
	{
		return m_channels;
	}

private:
	bool writePcm(const int16_t *samples, size_t frames);
	bool configureResampler(const AVChannelLayout &inputLayout,
				AVSampleFormat inputFormat, int inputRate);

	snd_pcm_t *m_pcm = nullptr;
	SwrContext *m_swr = nullptr;
	/* Input format the current resampler was built for; decoded frames
	 * that differ from this make writeFrame() rebuild it. */
	AVChannelLayout m_inputLayout{};
	AVSampleFormat m_inputFormat = AV_SAMPLE_FMT_NONE;
	int m_inputRate = 0;
	int m_sampleRate = 0;
	int m_channels = 0;
	bool m_firstPcmLogged = false;

	std::atomic<bool> m_baseSet{false};
	std::atomic<qint64> m_basePtsUs{0};
	/* End PTS of the newest frame the sink accepted.  The clock follows
	 * this stream-timeline value, so gaps in the stream (lost packets)
	 * do not make it drift away from the video. */
	std::atomic<qint64> m_clockEndPtsUs{AV_NOPTS_VALUE};
	std::atomic<qint64> m_writtenFrames{0};
	std::atomic<int> m_consecutiveFailures{0};
	std::atomic<int> m_volume{100};
	std::atomic<bool> m_muted{false};
	/* True when a pause dropped queued PCM; resume must re-prepare. */
	std::atomic<bool> m_pauseDropped{false};
	std::atomic<bool> m_paused{false};
};

#endif /* FFMPEGAUDIO_H */
