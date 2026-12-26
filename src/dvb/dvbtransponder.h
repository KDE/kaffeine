/*
 * dvbtransponder.h
 *
 * Copyright (C) 2007-2011 Christoph Pfister <christophpfister@gmail.com>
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

#ifndef DVBTRANSPONDER_H
#define DVBTRANSPONDER_H

#include <string.h>
#include <stdint.h>

#include <frontend.h>

#define AUTO_BANDWIDTH 0
#define AUTO_PARTIAL_RECEPTION (uint32_t)-1
#define AUTO_SOUND_BROADCASTING (uint32_t)-1
#define AUTO_INTERLEAVE (uint32_t)-1

class QDataStream;
class QString;
class DvbTransponder;

class DvbTransponderBase
{
public:
	enum TransmissionType {
		Invalid = 7,
		DvbC = 0,
		DvbS = 1,
		DvbS2 = 4,
		DvbT = 2,
		DvbT2 = 6,
		Atsc = 3,
		IsdbT = 5,
	};

	static QString bandwidthToString(uint32_t bandwidthHz);

protected:
	TransmissionType transmissionType : 8;
};

class DvbCTransponder : public DvbTransponderBase
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t modulation;
	uint32_t fecRate;
	int frequency; // Hz
	int symbolRate; // symbols per second
};

class DvbSTransponder : public DvbTransponderBase
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t polarization;
	uint32_t fecRate;
	int frequency; // kHz
	int symbolRate; // symbols per second
};

class DvbS2Transponder : public DvbSTransponder
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t modulation;
	uint32_t rollOff;
	// FIXME: add stream ID
};

class DvbTTransponder : public DvbTransponderBase
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t bandwidthHz;
	uint32_t modulation;
	uint32_t fecRateHigh;
	uint32_t fecRateLow;
	uint32_t transmissionMode;
	uint32_t guardInterval;
	uint32_t hierarchy;
	int frequency; // Hz
};

class DvbT2Transponder : public DvbTransponderBase
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t bandwidthHz;
	uint32_t modulation;
	uint32_t fecRateHigh;
	uint32_t fecRateLow;
	uint32_t transmissionMode;
	uint32_t guardInterval;
	uint32_t hierarchy;
	int streamId;	// called as PLP at the DVB-T2 standard specs
	int frequency; // Hz
};

class AtscTransponder : public DvbTransponderBase
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t modulation;
	int frequency; // Hz
};

class IsdbTTransponder : public DvbTransponderBase
{
public:

	bool fromString(const QString &string);
	QString toString() const;
	bool corresponds(const DvbTransponder &transponder) const;

	uint32_t bandwidthHz;
	uint32_t transmissionMode;
	uint32_t guardInterval;
	uint32_t partialReception;
	uint32_t soundBroadcasting;
	int subChannelId;
	int sbSegmentCount;
	int sbSegmentIdx;

	/* Per-Layer parameters */
	bool layerEnabled[3];
	uint32_t fecRate[3];
	uint32_t modulation[3];
	int segmentCount[3];
	uint32_t interleaving[3];

	int frequency; // Hz
};

class DvbTransponder
{
public:
	DvbTransponder()
	{
		data.transmissionType = DvbTransponderBase::Invalid;
	}

	explicit DvbTransponder(DvbTransponderBase::TransmissionType transmissionType_)
	{
		memset(&data, 0, sizeof(data));
		data.transmissionType = transmissionType_;
	}

	~DvbTransponder() { }

	DvbTransponderBase::TransmissionType getTransmissionType() const
	{
		return data.transmissionType;
	}

	void setTransmissionType(const DvbTransponderBase::TransmissionType type)
	{
		data.transmissionType = type;
	}

	bool isValid() const
	{
		return (data.transmissionType != DvbTransponderBase::Invalid);
	}

	int frequency();

	static DvbTransponder fromString(const QString &string); // linuxtv scan file format
	QString toString() const; // linuxtv scan file format

	/*
	 * corresponding in this context means that both tuning parameters will lead to the same
	 * transponder; note the tuning parameters don't have to be equal, it's sufficient that
	 * they can't coexist at the same time (for example the frequency difference between two
	 * channels in the same network has to be big enough because of bandwidth)
	 */

	bool corresponds(const DvbTransponder &transponder) const;

	template<class T> const T *as() const
	{
		if (data.transmissionType == transmissionTypeFor(static_cast<T *>(NULL))) {
			return reinterpret_cast<const T *>(&data);
		}

		return NULL;
	}

	template<class T> T *as()
	{
		if (data.transmissionType == transmissionTypeFor(static_cast<T *>(NULL))) {
			return reinterpret_cast<T *>(&data);
		}

		return NULL;
	}

private:
	DvbTransponderBase::TransmissionType transmissionTypeFor(const DvbCTransponder *) const
	{
		return DvbTransponderBase::DvbC;
	}

	DvbTransponderBase::TransmissionType transmissionTypeFor(const DvbSTransponder *) const
	{
		return DvbTransponderBase::DvbS;
	}

	DvbTransponderBase::TransmissionType transmissionTypeFor(const DvbS2Transponder *) const
	{
		return DvbTransponderBase::DvbS2;
	}

	DvbTransponderBase::TransmissionType transmissionTypeFor(const DvbTTransponder *) const
	{
		return DvbTransponderBase::DvbT;
	}

	DvbTransponderBase::TransmissionType transmissionTypeFor(const DvbT2Transponder *) const
	{
		return DvbTransponderBase::DvbT2;
	}

	DvbTransponderBase::TransmissionType transmissionTypeFor(const AtscTransponder *) const
	{
		return DvbTransponderBase::Atsc;
	}

	DvbTransponderBase::TransmissionType transmissionTypeFor(const IsdbTTransponder *) const
	{
		return DvbTransponderBase::IsdbT;
	}
	union {
		DvbTransponderBase::TransmissionType transmissionType : 8;
		DvbCTransponder dvbCTransponder;
		DvbSTransponder dvbSTransponder;
		DvbS2Transponder dvbS2Transponder;
		DvbTTransponder dvbTTransponder;
		DvbT2Transponder dvbT2Transponder;
		AtscTransponder atscTransponder;
		IsdbTTransponder isdbTTransponder;
	} data;
};

#endif /* DVBTRANSPONDER_H */