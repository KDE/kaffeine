/*
 * ffmpegaudio.cpp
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

#include "ffmpegaudio.h"

#include <QDebug>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <limits>

#include <poll.h>
#include <unistd.h>

#include <alsa/asoundlib.h>

/* How long one write may stall on a full sink before we give up and
 * report the audio path as broken (20 * 50 ms = 1 s). */
constexpr int kMaxPollRetries = 20;
constexpr int kPollTimeoutMs = 50;

/* How many consecutive rejected write batches until audio gives up on
 * this session and the video runs on its own clock. */
constexpr int kMaxConsecutiveFailures = 3;

/* An audio PTS jump larger than this means the stream lost audio
 * data (corrupt or missing packets); worth a warning, not silence. */
constexpr qint64 kAudioGapWarnUs = 200000;

/* Candidate output rates, tried in order when the device cannot use
 * the source rate directly. */
const QVector<int> kFallbackRates = { 48000, 44100, 32000 };

int FfmpegAudio::negotiateRate(int sourceRate, const QVector<int> &supported)
{
	if (supported.isEmpty())
		return sourceRate;

	/* Prefer the source rate; otherwise take the closest candidate. */
	int best = supported.first();
	int bestDistance = std::abs(sourceRate - best);
	for (int rate : supported) {
		const int distance = std::abs(sourceRate - rate);
		if (distance < bestDistance) {
			best = rate;
			bestDistance = distance;
		}
	}
	return best;
}

int FfmpegAudio::negotiateChannels(int sourceChannels, int maxChannels)
{
	int channels = sourceChannels > 0 ? sourceChannels : 1;
	if (maxChannels > 0)
		channels = std::min(channels, maxChannels);
	return std::max(1, channels);
}

qint64 FfmpegAudio::positionUs(qint64 basePtsUs, qint64 writtenFrames,
			       qint64 delayFrames, int sampleRate)
{
	if (sampleRate <= 0)
		return basePtsUs;

	qint64 playedFrames = writtenFrames - delayFrames;
	if (playedFrames < 0)
		playedFrames = 0;

	return basePtsUs + playedFrames * 1000000 / sampleRate;
}

void FfmpegAudio::applyGain(int16_t *samples, size_t count, double gain)
{
	if (gain == 1.0)
		return;

	for (size_t i = 0; i < count; ++i) {
		const double scaled = samples[i] * gain;
		/* Round, then clip to the int16 range. */
		qint64 value = static_cast<qint64>(std::llround(scaled));
		value = std::clamp(value,
				   static_cast<qint64>(std::numeric_limits<int16_t>::min()),
				   static_cast<qint64>(std::numeric_limits<int16_t>::max()));
		samples[i] = static_cast<int16_t>(value);
	}
}

QStringList FfmpegAudio::deviceNames()
{
	QStringList names;

	void **hints = nullptr;
	if (snd_device_name_hint(-1, "pcm", &hints) < 0 || hints == nullptr)
		return names;

	QStringList raw;
	for (void **hint = hints; *hint != nullptr; ++hint) {
		const char *name = snd_device_name_get_hint(*hint, "NAME");
		const char *ioId = snd_device_name_get_hint(*hint, "IOID");
		if (name == nullptr)
			continue;
		/* Skip capture-only devices; ALSA does not always say. */
		if (ioId != nullptr &&
		    QString::fromUtf8(ioId) == QLatin1String("Input"))
			continue;

		const QString device = QString::fromUtf8(name);
		if (!raw.contains(device))
			raw.append(device);
	}
	snd_device_name_free_hint(hints);

	/* "default" first: it is the friendly, always-present entry. */
	if (raw.contains(QStringLiteral("default"))) {
		names.append(QStringLiteral("default"));
		raw.removeAll(QStringLiteral("default"));
	}
	names += raw;
	return names;
}

FfmpegAudio::FfmpegAudio()
{
}

FfmpegAudio::~FfmpegAudio()
{
	close();
}

void FfmpegAudio::setPaused(bool paused)
{
	if (!m_pcm)
		return;

	const bool wasPaused = m_paused.exchange(paused, std::memory_order_acq_rel);
	if (wasPaused == paused)
		return;

	if (paused) {
		if (snd_pcm_pause(m_pcm, 1) < 0) {
			snd_pcm_drop(m_pcm);
			m_pauseDropped.store(true, std::memory_order_release);
		}
		return;
	}

	if (m_pauseDropped.exchange(false, std::memory_order_acq_rel))
		snd_pcm_prepare(m_pcm);
	else if (snd_pcm_pause(m_pcm, 0) < 0)
		snd_pcm_prepare(m_pcm);
}

void FfmpegAudio::close(bool drain)
{
	if (m_swr) {
		swr_free(&m_swr);
	}
	if (m_pcm) {
		if (drain && !m_paused.load(std::memory_order_acquire) &&
		    m_consecutiveFailures.load(std::memory_order_relaxed) <
			    kMaxConsecutiveFailures)
			snd_pcm_drain(m_pcm);
		else
			snd_pcm_drop(m_pcm);
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
	}
	m_pauseDropped.store(false, std::memory_order_release);
	m_paused.store(false, std::memory_order_release);
	m_clockEndPtsUs.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
	m_sampleRate = 0;
	m_channels = 0;
	av_channel_layout_uninit(&m_inputLayout);
	m_inputFormat = AV_SAMPLE_FMT_NONE;
	m_inputRate = 0;
	m_firstPcmLogged = false;
	m_baseSet.store(false, std::memory_order_relaxed);
	m_basePtsUs.store(0, std::memory_order_relaxed);
	m_writtenFrames.store(0, std::memory_order_relaxed);
}

bool FfmpegAudio::configureResampler(const AVChannelLayout &inputLayout,
					 AVSampleFormat inputFormat, int inputRate)
{
	if (inputLayout.nb_channels <= 0 || inputFormat == AV_SAMPLE_FMT_NONE ||
	    inputRate <= 0 || m_sampleRate <= 0 || m_channels <= 0)
		return false;

	AVChannelLayout outputLayout{};
	av_channel_layout_default(&outputLayout,
				  static_cast<unsigned>(m_channels));
	AVChannelLayout savedInputLayout{};
	if (av_channel_layout_copy(&savedInputLayout, &inputLayout) < 0) {
		av_channel_layout_uninit(&outputLayout);
		return false;
	}

	SwrContext *resampler = nullptr;
	const int allocResult = swr_alloc_set_opts2(
		&resampler, &outputLayout, AV_SAMPLE_FMT_S16, m_sampleRate,
		&inputLayout, inputFormat, inputRate, 0, nullptr);
	av_channel_layout_uninit(&outputLayout);
	if (allocResult < 0 || !resampler || swr_init(resampler) < 0) {
		swr_free(&resampler);
		av_channel_layout_uninit(&savedInputLayout);
		return false;
	}

	swr_free(&m_swr);
	av_channel_layout_uninit(&m_inputLayout);
	m_swr = resampler;
	m_inputLayout = savedInputLayout;
	m_inputFormat = inputFormat;
	m_inputRate = inputRate;
	return true;
}

FfmpegAudio::OpenResult FfmpegAudio::open(const QString &device,
					  const AVCodecParameters *source)
{
	close();
	m_consecutiveFailures.store(0, std::memory_order_relaxed);

	if (source == nullptr || source->ch_layout.nb_channels <= 0 ||
	    source->format == AV_SAMPLE_FMT_NONE)
		return OpenResult::Error;

	int ret = snd_pcm_open(&m_pcm, qPrintable(device),
			       SND_PCM_STREAM_PLAYBACK, 0);
	if (ret < 0) {
		qWarning() << "FFmpeg backend: cannot open audio device"
			   << device << " ALSA:" << snd_strerror(ret);
		m_pcm = nullptr;
		return OpenResult::NoDevice;
	}

	snd_pcm_hw_params_t *hwParams = nullptr;
	snd_pcm_hw_params_alloca(&hwParams);
	if (snd_pcm_hw_params_any(m_pcm, hwParams) < 0) {
		qWarning() << "FFmpeg backend: audio device" << device
			   << "has no usable hardware parameters";
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		return OpenResult::Error;
	}

	if (snd_pcm_hw_params_set_access(m_pcm, hwParams,
					 SND_PCM_ACCESS_RW_INTERLEAVED) < 0) {
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		return OpenResult::Unsupported;
	}
	if (snd_pcm_hw_params_set_format(m_pcm, hwParams,
					 SND_PCM_FORMAT_S16_LE) < 0) {
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		return OpenResult::Unsupported;
	}

	/* Channel count: the source layout first, then stereo, then mono. */
	const int wantedChannels = source->ch_layout.nb_channels;
	int chosenChannels = 0;
	for (int channels : { wantedChannels, 2, 1 }) {
		if (channels <= 0)
			continue;
		if (snd_pcm_hw_params_set_channels(m_pcm, hwParams,
						   static_cast<unsigned>(channels)) >= 0) {
			chosenChannels = channels;
			break;
		}
	}
	if (chosenChannels == 0) {
		qWarning() << "FFmpeg backend: audio device" << device
			   << "supports none of the channel counts"
			   << wantedChannels << "2 1";
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		return OpenResult::Unsupported;
	}

	/* Rate: the source rate first, then the common fallbacks. */
	const int sourceRate = source->sample_rate > 0 ? source->sample_rate : 48000;
	int chosenRate = 0;
	for (int rate : QVector<int>({ sourceRate }) + kFallbackRates) {
		if (snd_pcm_hw_params_set_rate(m_pcm, hwParams,
					       static_cast<unsigned>(rate),
					       0) >= 0) {
			chosenRate = rate;
			break;
		}
	}
	if (chosenRate == 0) {
		qWarning() << "FFmpeg backend: audio device" << device
			   << "supports none of the sample rates" << sourceRate;
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		return OpenResult::Unsupported;
	}

	/* Half a second of buffer keeps the sink fed across scheduler
	 * hiccups without adding audible latency to the clock.  Passing 0
	 * to set_buffer_size_near() would only query the minimum, so ask
	 * for the real value explicitly. */
	snd_pcm_uframes_t bufferSize =
	    static_cast<snd_pcm_uframes_t>(chosenRate) / 2;
	snd_pcm_hw_params_set_buffer_size_near(m_pcm, hwParams, &bufferSize);

	if (snd_pcm_hw_params(m_pcm, hwParams) < 0) {
		qWarning() << "FFmpeg backend: cannot apply audio parameters on"
			   << device;
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		return OpenResult::Error;
	}

	/* Read the values the device actually accepted. */
	unsigned int appliedRate = 0;
	unsigned int appliedChannels = 0;
	snd_pcm_hw_params_get_rate(hwParams, &appliedRate, nullptr);
	snd_pcm_hw_params_get_channels(hwParams, &appliedChannels);

	/* Start playback as soon as one full period is available. */
	snd_pcm_sw_params_t *swParams = nullptr;
	snd_pcm_sw_params_alloca(&swParams);
	snd_pcm_sw_params_current(m_pcm, swParams);
	snd_pcm_uframes_t periodSize = 0;
	snd_pcm_hw_params_get_period_size(hwParams, &periodSize, nullptr);
	snd_pcm_sw_params_set_start_threshold(m_pcm, swParams, periodSize);
	snd_pcm_sw_params(m_pcm, swParams);

	/* The write loop polls for space instead of blocking forever. */
	snd_pcm_nonblock(m_pcm, 1);

	m_sampleRate = static_cast<int>(appliedRate);
	m_channels = static_cast<int>(appliedChannels);

	/* Resample the decoded audio into the negotiated PCM layout. */
	if (!configureResampler(source->ch_layout,
				static_cast<AVSampleFormat>(source->format),
				source->sample_rate > 0
				? source->sample_rate
				: m_sampleRate)) {
		qWarning() << "FFmpeg backend: cannot create the audio resampler";
		snd_pcm_close(m_pcm);
		m_pcm = nullptr;
		m_sampleRate = 0;
		m_channels = 0;
		return OpenResult::Unsupported;
	}

	qInfo() << "FFmpeg backend: audio sink" << device
		<< "source codec" << avcodec_get_name(source->codec_id)
		<< "input" << m_inputRate << "Hz"
		<< av_get_sample_fmt_name(m_inputFormat)
		<< source->ch_layout.nb_channels << "channel(s); output"
		<< m_sampleRate << "Hz," << m_channels << "channel(s)";
	return OpenResult::Ok;
}

bool FfmpegAudio::writePcm(const int16_t *samples, size_t frames)
{
	size_t offset = 0;
	int pollRetries = 0;

	while (offset < frames) {
		snd_pcm_sframes_t written =
		    snd_pcm_writei(m_pcm, samples + offset * m_channels,
				  static_cast<snd_pcm_uframes_t>(frames - offset));

		if (written > 0) {
			offset += static_cast<size_t>(written);
			/* Credit the samples that reached the sink immediately: a
			 * later failure in this call must not lose that credit,
			 * because those samples are already playing. */
			m_writtenFrames.fetch_add(written,
						  std::memory_order_relaxed);
			pollRetries = 0;
			continue;
		}
		if (written == 0) {
			/* No progress at all: treat it like a stalled sink
			 * instead of spinning forever. */
			qWarning() << "FFmpeg backend: audio sink made no progress";
			return false;
		}

		if (written == -EPIPE) {
			/* XRUN: recover and replay the pending data. */
			if (snd_pcm_recover(m_pcm, -EPIPE, 0) < 0) {
				qWarning() << "FFmpeg backend: audio XRUN recovery failed";
				return false;
			}
			continue;
		}
		if (written == -EINTR) {
			continue;
		}
		if (written == -EAGAIN) {
			/* The sink is full: wait for it to drain. */
			if (++pollRetries > kMaxPollRetries) {
				const int failures = ++m_consecutiveFailures;
				if (failures == kMaxConsecutiveFailures) {
					qWarning() << "FFmpeg backend: audio sink stalled;"
					       << "disabling audio and continuing video-only";
				} else if (failures < kMaxConsecutiveFailures) {
					qWarning() << "FFmpeg backend: audio sink stalled";
				}
				return false;
			}
			const int count = snd_pcm_poll_descriptors_count(m_pcm);
			if (count > 0) {
				pollfd descriptors[8];
				const int used = std::min(count, 8);
				/* A broken descriptor handle must not burn the retry
				 * budget in a single millisecond. */
				if (snd_pcm_poll_descriptors(m_pcm, descriptors, used) < 0) {
					qWarning() << "FFmpeg backend: audio sink poll"
					       << "descriptors unavailable";
					return false;
				}
				const int ready = poll(descriptors, used, kPollTimeoutMs);
				if (ready < 0 && errno != EINTR) {
					qWarning() << "FFmpeg backend: audio sink poll"
					       << "failed with errno" << errno;
					return false;
				}
				if (ready > 0) {
					/* Translate raw events: an error or suspended sink
					 * must be recovered, not spun on until the retry
					 * budget is exhausted. */
					unsigned short revents = 0;
					snd_pcm_poll_descriptors_revents(m_pcm, descriptors,
									      used, &revents);
					if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
						if (snd_pcm_state(m_pcm) == SND_PCM_STATE_SUSPENDED &&
						    snd_pcm_resume(m_pcm) >= 0) {
							qInfo() << "FFmpeg backend: audio sink"
							       << "resumed after a suspend error";
							continue;
						}
						if (snd_pcm_recover(m_pcm, -EPIPE, 1) < 0) {
							qWarning() << "FFmpeg backend: audio sink"
							       << "error recovery failed";
							return false;
						}
						continue;
					}
				}
			} else {
				usleep(kPollTimeoutMs * 1000);
			}
			continue;
		}

		qWarning() << "FFmpeg backend: audio write failed:"
			   << snd_strerror(static_cast<int>(written));
		return false;
	}

	m_consecutiveFailures.store(0, std::memory_order_relaxed);
	return true;
}

bool FfmpegAudio::writeFrame(const AVFrame *frame, qint64 ptsUs)
{
	if (!isOpen() || frame == nullptr || frame->nb_samples <= 0)
		return false;

	/* A sink that keeps rejecting writes (no real output device, or a
	 * dead one) must not stall the playback worker forever: after
	 * kMaxConsecutiveFailures in a row, treat audio as gone for good
	 * and let the session continue video-only. */
	if (m_consecutiveFailures.load(std::memory_order_relaxed) >=
	    kMaxConsecutiveFailures)
		return false;

	const AVChannelLayout &inputLayout = frame->ch_layout.nb_channels > 0
		? frame->ch_layout
		: m_inputLayout;
	const AVSampleFormat inputFormat = frame->format >= 0
		? static_cast<AVSampleFormat>(frame->format)
		: m_inputFormat;
	const int inputRate = frame->sample_rate > 0 ? frame->sample_rate
						     : m_inputRate;
	if (inputFormat != m_inputFormat || inputRate != m_inputRate ||
	    av_channel_layout_compare(&inputLayout, &m_inputLayout) != 0) {
		qWarning() << "FFmpeg backend: decoded audio format changed; rebuilding resampler from"
			   << av_get_sample_fmt_name(m_inputFormat) << m_inputRate << "Hz"
			   << m_inputLayout.nb_channels << "channel(s) to"
			   << av_get_sample_fmt_name(inputFormat) << inputRate << "Hz"
			   << inputLayout.nb_channels << "channel(s)";
		if (!configureResampler(inputLayout, inputFormat, inputRate)) {
			qWarning() << "FFmpeg backend: cannot reconfigure audio resampler";
			return false;
		}
	}

	/*
	 * Enough room for the resampler output: ask swresample for its
	 * bound instead of guessing a capacity that may be too small.
	 */
	const int capacity = swr_get_out_samples(m_swr, frame->nb_samples);
	if (capacity < 0) {
		qWarning() << "FFmpeg backend: cannot determine audio resampler output size";
		return false;
	}
	std::vector<int16_t> buffer(static_cast<size_t>(std::max(capacity, 1)) *
				    static_cast<size_t>(m_channels));
	uint8_t *out = reinterpret_cast<uint8_t *>(buffer.data());

	const int converted = swr_convert(m_swr, &out, std::max(capacity, 1),
					  frame->extended_data,
					  frame->nb_samples);
	if (converted < 0) {
		qWarning() << "FFmpeg backend: audio resampling failed";
		return false;
	}
	if (converted == 0)
		return true;

	/* Software gain: mute writes silence but keeps the timing, and
	 * the volume scales the samples with clipping protection. */
	double gain = m_muted.load(std::memory_order_relaxed) ? 0.0
							 : m_volume.load(std::memory_order_relaxed) / 100.0;
	if (gain != 1.0)
		applyGain(buffer.data(),
			  static_cast<size_t>(converted) *
			      static_cast<size_t>(m_channels),
			  gain);

	if (!writePcm(buffer.data(), static_cast<size_t>(converted)))
		return false;

	if (!m_firstPcmLogged) {
		const size_t sampleCount = static_cast<size_t>(converted) *
					   static_cast<size_t>(m_channels);
		int peak = 0;
		long double sumSquares = 0.0;
		for (size_t i = 0; i < sampleCount; ++i) {
			const int sample = buffer[i];
			peak = std::max(peak, std::abs(sample));
			sumSquares += static_cast<long double>(sample) * sample;
		}
		const double rms = std::sqrt(static_cast<double>(
			sumSquares / std::max<size_t>(sampleCount, 1)));
		qInfo() << "FFmpeg backend: first PCM block accepted; input"
			<< av_get_sample_fmt_name(m_inputFormat) << m_inputRate << "Hz"
			<< m_inputLayout.nb_channels << "channel(s), output"
			<< m_sampleRate << "Hz" << m_channels << "channel(s),"
			<< converted << "frames, peak" << peak << "RMS" << rms;
		m_firstPcmLogged = true;
	}

	/*
	 * The sink accepted the samples, so the clock may advance.  Anchor
	 * at the first accepted frame with a known presentation time and
	 * then track the end of the accepted timeline (ffplay does the same:
	 * audio_clock = frame PTS + nb_samples / sample_rate).  Following
	 * the PTS end instead of the submitted-frame count keeps the clock
	 * on the stream timeline even when the stream loses audio data.
	 * writeFrame() runs on the playback worker thread only.
	 */
	if (ptsUs != AV_NOPTS_VALUE && m_sampleRate > 0) {
		if (!m_baseSet.exchange(true, std::memory_order_acq_rel))
			m_basePtsUs.store(ptsUs, std::memory_order_relaxed);

		const qint64 endPtsUs =
		    ptsUs + static_cast<qint64>(converted) * 1000000 /
			     m_sampleRate;
		const qint64 previousEndUs =
		    m_clockEndPtsUs.exchange(endPtsUs,
					       std::memory_order_relaxed);
		if (previousEndUs != AV_NOPTS_VALUE &&
		    ptsUs - previousEndUs > kAudioGapWarnUs)
			qWarning() << "FFmpeg backend: audio PTS gap"
				   << (ptsUs - previousEndUs) / 1000
				   << "ms (lost audio data?)";
	}

	return true;
}

bool FfmpegAudio::sinkDisabled() const
{
	return m_consecutiveFailures.load(std::memory_order_relaxed) >=
	       kMaxConsecutiveFailures;
}

qint64 FfmpegAudio::anchorPtsUs() const
{
	if (!m_baseSet.load(std::memory_order_relaxed))
		return AV_NOPTS_VALUE;
	return m_basePtsUs.load(std::memory_order_relaxed);
}

qint64 FfmpegAudio::positionUs() const
{
	if (!isOpen())
		return 0;

	snd_pcm_sframes_t delay = 0;
	/* A failed or negative delay query must not push the clock past
	 * the data that was actually submitted. */
	if (snd_pcm_delay(m_pcm, &delay) < 0 || delay < 0)
		delay = 0;

	/* Report the position relative to the anchor, like the video
	 * clock, so the two can be compared directly. */
	const qint64 base = m_basePtsUs.load(std::memory_order_relaxed);
	const qint64 endPtsUs = m_clockEndPtsUs.load(std::memory_order_relaxed);
	if (endPtsUs != AV_NOPTS_VALUE && m_sampleRate > 0) {
		/* Timeline clock: where the accepted stream sits now, minus
		 * what the sink still buffers. */
		const qint64 delayUs = delay * 1000000 / m_sampleRate;
		return (endPtsUs - delayUs) - base;
	}

	/* Fallback while no frame with a known PTS was accepted yet. */
	return positionUs(base, m_writtenFrames.load(std::memory_order_relaxed),
			  delay, m_sampleRate) - base;
}

qint64 FfmpegAudio::positionMs() const
{
	return positionUs() / 1000;
}

void FfmpegAudio::setVolume(int volume)
{
	m_volume.store(std::clamp(volume, 0, 200), std::memory_order_relaxed);
}

int FfmpegAudio::volume() const
{
	return m_volume.load(std::memory_order_relaxed);
}

void FfmpegAudio::setMuted(bool muted)
{
	m_muted.store(muted, std::memory_order_relaxed);
}

bool FfmpegAudio::muted() const
{
	return m_muted.load(std::memory_order_relaxed);
}