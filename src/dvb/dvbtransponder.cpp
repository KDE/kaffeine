/*
 * dvbtransponder.cpp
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

#include "../log.h"

#include <QTextStream>
#include <QString>

#include <frontend.h>
#include <libdvbv5/dvb-fe.h>

#include <stdint.h>

#include "dvbtransponder.h"

// Maps native fe_modulation values to scan-file tokens.
static const char *modulationToLinuxtv(uint32_t modulation)
{
	switch (modulation) {
	case QPSK: return "QPSK";
	case QAM_16: return "QAM16";
	case QAM_32: return "QAM32";
	case QAM_64: return "QAM64";
	case QAM_128: return "QAM128";
	case QAM_256: return "QAM256";
	case QAM_AUTO: return "AUTO";
	case VSB_8: return "8VSB";
	case VSB_16: return "16VSB";
	case PSK_8: return "8PSK";
	case APSK_16: return "16APSK";
	case APSK_32: return "32APSK";
	case DQPSK: return "DQPSK";
	case QAM_4_NR: return "QAM4_NR";
	case QAM_1024: return "QAM1024";
	case QAM_4096: return "QAM4096";
	case APSK_8_L: return "8APSK_L";
	case APSK_16_L: return "16APSK_L";
	case APSK_32_L: return "32APSK_L";
	case APSK_64: return "64APSK";
	case APSK_64_L: return "64APSK_L";
	}

	return NULL;
}

// Maps native fe_transmit_mode values to scan-file tokens.
static const char *transmissionModeToToken(uint32_t transmissionMode)
{
	switch (transmissionMode) {
	case TRANSMISSION_MODE_2K: return "2k";
	case TRANSMISSION_MODE_8K: return "8k";
	case TRANSMISSION_MODE_AUTO: return "AUTO";
	case TRANSMISSION_MODE_4K: return "4k";
	case TRANSMISSION_MODE_1K: return "1k";
	case TRANSMISSION_MODE_16K: return "16k";
	case TRANSMISSION_MODE_32K: return "32k";
	case TRANSMISSION_MODE_C1: return "C1";
	case TRANSMISSION_MODE_C3780: return "C3780";
	}

	return NULL;
}

// Maps native polarization values to scan-file tokens.
static const char *polarizationToToken(uint32_t polarization)
{
	switch (polarization) {
	case POLARIZATION_OFF: return "-";
	case POLARIZATION_H: return "H";
	case POLARIZATION_V: return "V";
	case POLARIZATION_L: return "L";
	case POLARIZATION_R: return "R";
	}

	return NULL;
}

// Maps ISDB-T time interleaving wire values to scan-file tokens.
static const char *isdbTInterleavingToToken(uint32_t interleaving)
{
	switch (interleaving) {
	case 0: return "0";
	case 1: return "1";
	case 2: return "2";
	case 4: return "4";
	case 8: return "8";
	case 16: return "16";
	}

	return NULL;
}

QString DvbTransponderBase::bandwidthToString(uint32_t bandwidthHz)
{
	if (bandwidthHz == AUTO_BANDWIDTH) {
		return QString::fromLatin1("AUTO");
	}

	const uint32_t mhz = bandwidthHz / 1000000;

	if (mhz >= 2) {
		return QString::number(mhz) + QLatin1String("MHz");
	}

	const uint32_t fraction = (bandwidthHz % 1000000) / 100000;

	return QString::number(mhz) + '.' + QString::number(fraction) + QLatin1String("MHz");
}

class DvbChannelStringReader
{
public:
	explicit DvbChannelStringReader(const QString &string_) : string(string_)
	{
		stream.setString(&string);
		stream.setIntegerBase(10);
	}

	~DvbChannelStringReader() { }

	bool isValid() const
	{
		return (stream.status() == QTextStream::Ok);
	}

	void readInt(int &value)
	{
		stream >> value;
	}

	/*
	 * Looks the token up in a NULL-terminated table indexed by the
	 * kernel constants and returns its index.
	 */
	uint32_t readEnum(const char *const *names, Qt::CaseSensitivity caseSensitivity = Qt::CaseSensitive)
	{
		QString token;
		stream >> token;

		for (unsigned int i = 0; names[i] != NULL; ++i) {
			if (token.compare(QLatin1String(names[i]), caseSensitivity) == 0) {
				return i;
			}
		}

		stream.setStatus(QTextStream::ReadCorruptData);
		return 0;
	}

	uint32_t readTransmissionMode()
	{
		QString token;
		stream >> token;

		const unsigned int count = sizeof(fe_transmission_mode_name) / sizeof(*fe_transmission_mode_name);

		for (uint32_t i = 0; i < count; i++) {
			const char *entry = transmissionModeToToken(i);

			if ((entry != NULL) && (token.compare(QLatin1String(entry), Qt::CaseInsensitive) == 0)) {
				return i;
			}
		}

		// Values without a scan-file token are recognized by the names
		// exported by libdvbv5.
		for (uint32_t i = 0; i < count; i++) {
			const char *name = fe_transmission_mode_name[i];

			if ((name != NULL) && (token.compare(QLatin1String(name), Qt::CaseInsensitive) == 0)) {
				return i;
			}
		}

		stream.setStatus(QTextStream::ReadCorruptData);
		return 0;
	}

	uint32_t readPolarization()
	{
		QString token;
		stream >> token;

		const unsigned int count = sizeof(dvb_sat_pol_name) / sizeof(*dvb_sat_pol_name);

		for (uint32_t i = 0; i < count; i++) {
			const char *entry = polarizationToToken(i);

			if ((entry != NULL) && (token == QLatin1String(entry))) {
				return i;
			}
		}

		// Values without a scan-file token are recognized by the names
		// exported by libdvbv5.
		for (uint32_t i = 0; i < count; i++) {
			const char *name = dvb_sat_pol_name[i];

			if ((name != NULL) && (token == QLatin1String(name))) {
				return i;
			}
		}

		stream.setStatus(QTextStream::ReadCorruptData);
		return 0;
	}

	uint32_t readIsdbTInterleaving()
	{
		QString token;
		stream >> token;

		if (token == QLatin1String("AUTO")) {
			return (uint32_t)-1;
		}

		bool ok;
		const uint32_t value = token.toUInt(&ok, 10);
		const char *entry = isdbTInterleavingToToken(value);

		if (!ok || (entry == NULL) || (token != QLatin1String(entry))) {
			stream.setStatus(QTextStream::ReadCorruptData);
			return 0;
		}

		return value;
	}

	uint32_t readIsdbTFlag()
	{
		QString token;
		stream >> token;

		if (token == QLatin1String("AUTO")) {
			return (uint32_t)-1;
		}

		if (token == QLatin1String("0")) {
			return 0;
		}

		if (token == QLatin1String("1")) {
			return 1;
		}

		stream.setStatus(QTextStream::ReadCorruptData);
		return 0;
	}

	uint32_t readModulation()
	{
		QString token;
		stream >> token;

		const unsigned int count = sizeof(fe_modulation_name) / sizeof(*fe_modulation_name);

		for (uint32_t i = 0; i < count; i++) {
			const char *entry = modulationToLinuxtv(i);

			if ((entry != NULL) && (token == QLatin1String(entry))) {
				return i;
			}
		}

		// Values without a scan-file token are recognized by the names
		// exported by libdvbv5.
		for (uint32_t i = 0; i < count; i++) {
			if ((fe_modulation_name[i] != NULL) && (token == QLatin1String(fe_modulation_name[i]))) {
				return i;
			}
		}

		stream.setStatus(QTextStream::ReadCorruptData);
		return QAM_AUTO;
	}

	/* Bandwidth tokens carry the value in Hz ("6MHz", "1.7MHz"). */
	uint32_t readBandwidth()
	{
		QString token;
		stream >> token;

		if (token == QLatin1String("AUTO")) {
			return AUTO_BANDWIDTH;
		}

		if (!token.endsWith(QLatin1String("MHz"))) {
			stream.setStatus(QTextStream::ReadCorruptData);
			return 0;
		}

		bool ok;
		const double mhz = token.left(token.length() - 3).toDouble(&ok);

		if (!ok || (mhz <= 0.0)) {
			stream.setStatus(QTextStream::ReadCorruptData);
			return 0;
		}

		return (uint32_t)(mhz * 1000000.0 + 0.5);
	}

	void checkChar(const QChar &value)
	{
		QString token;
		stream >> token;

		if (token != value) {
			stream.setStatus(QTextStream::ReadCorruptData);
		}
	}

	void checkString(const QString &value)
	{
		QString token;
		stream >> token;

		if (token != value) {
			stream.setStatus(QTextStream::ReadCorruptData);
		}
	}

private:
	QString string;
	QTextStream stream;
};

class DvbChannelStringWriter
{
public:
	DvbChannelStringWriter()
	{
		stream.setString(&string);
	}

	~DvbChannelStringWriter() { }

	QString getString()
	{
		string.chop(1);
		return string;
	}

	void writeInt(int value)
	{
		stream << value << ' ';
	}

	/*
	 * Writes the token of a table indexed by the kernel constants;
	 * values without a token fall back to AUTO.
	 */
	void writeEnum(uint32_t value, const char *const *names, size_t count, const char *propertyName)
	{
		const char *entry = (value < count) ? names[value] : NULL;

		if (entry == NULL) {
			qCWarning(logDvb, "Unrecognized %s: %u", propertyName, value);

			entry = "AUTO";
		}

		stream << entry << ' ';
	}

	template<size_t N> void writeEnum(uint32_t value, const char *const (&names)[N], const char *propertyName)
	{
		writeEnum(value, names, N, propertyName);
	}

	void writeTransmissionMode(uint32_t transmissionMode)
	{
		const char *token = transmissionModeToToken(transmissionMode);

		if (token == NULL) {
			qCWarning(logDvb, "Unrecognized transmission mode: %u", transmissionMode);

			token = "AUTO";
		}

		stream << token << ' ';
	}

	void writePolarization(uint32_t polarization)
	{
		const char *token = polarizationToToken(polarization);

		if (token == NULL) {
			qCWarning(logDvb, "Unrecognized polarization type: %u", polarization);

			token = "AUTO";
		}

		stream << token << ' ';
	}

	void writeIsdbTInterleaving(uint32_t interleaving)
	{
		const char *token;

		if (interleaving == (uint32_t)-1) {
			token = "AUTO";
		} else {
			token = isdbTInterleavingToToken(interleaving);

			if (token == NULL) {
				qCWarning(logDvb, "Unrecognized interleaving: %u", interleaving);

				token = "AUTO";
			}
		}

		stream << token << ' ';
	}

	void writeIsdbTFlag(uint32_t value, const char *propertyName)
	{
		const char *token;

		if (value == (uint32_t)-1) {
			token = "AUTO";
		} else if (value == 0) {
			token = "0";
		} else if (value == 1) {
			token = "1";
		} else {
			qCWarning(logDvb, "Unrecognized %s: %u", propertyName, value);

			token = "AUTO";
		}

		stream << token << ' ';
	}

	void writeModulation(uint32_t modulation)
	{
		const char *token = modulationToLinuxtv(modulation);

		if (token != NULL) {
			stream << token << ' ';
		} else {
			stream << (uint)modulation << ' ';
		}
	}

	void writeBandwidth(uint32_t bandwidthHz)
	{
		stream << DvbTransponderBase::bandwidthToString(bandwidthHz) << ' ';
	}

	void writeChar(const QChar &value)
	{
		stream << value << ' ';
	}

	void writeString(const QString &value)
	{
		stream << value << ' ';
	}

private:
	QString string;
	QTextStream stream;
};

bool DvbCTransponder::fromString(const QString &string)
{
	DvbChannelStringReader reader(string);
	reader.checkChar(QLatin1Char('C'));
	reader.readInt(frequency);
	reader.readInt(symbolRate);
	fecRate = reader.readEnum(fe_code_rate_name);
	modulation = reader.readModulation();
	return reader.isValid();
}

QString DvbCTransponder::toString() const
{
	DvbChannelStringWriter writer;
	writer.writeChar(QLatin1Char('C'));
	writer.writeInt(frequency);
	writer.writeInt(symbolRate);
	writer.writeEnum(fecRate, fe_code_rate_name, "FEC rate");
	writer.writeModulation(modulation);
	return writer.getString();
}

bool DvbCTransponder::corresponds(const DvbTransponder &transponder) const
{
	const DvbCTransponder *dvbCTransponder = transponder.as<DvbCTransponder>();

	return ((dvbCTransponder != NULL) &&
		(qAbs(dvbCTransponder->frequency - frequency) <= 2000000));
}

bool DvbSTransponder::fromString(const QString &string)
{
	DvbChannelStringReader reader(string);
	reader.checkChar(QLatin1Char('S'));
	reader.readInt(frequency);
	polarization = reader.readPolarization();
	reader.readInt(symbolRate);
	fecRate = reader.readEnum(fe_code_rate_name);
	return reader.isValid();
}

QString DvbSTransponder::toString() const
{
	DvbChannelStringWriter writer;
	writer.writeChar(QLatin1Char('S'));
	writer.writeInt(frequency);
	writer.writePolarization(polarization);
	writer.writeInt(symbolRate);
	writer.writeEnum(fecRate, fe_code_rate_name, "FEC rate");
	return writer.getString();
}

bool DvbSTransponder::corresponds(const DvbTransponder &transponder) const
{
	const DvbSTransponder *dvbSTransponder = transponder.as<DvbSTransponder>();

	return ((dvbSTransponder != NULL) &&
		(dvbSTransponder->polarization == polarization) &&
		(qAbs(dvbSTransponder->frequency - frequency) <= 2000));
}

bool DvbS2Transponder::fromString(const QString &string)
{
	DvbChannelStringReader reader(string);
	reader.checkString(QLatin1String("S2"));
	reader.readInt(frequency);
	polarization = reader.readPolarization();
	reader.readInt(symbolRate);
	fecRate = reader.readEnum(fe_code_rate_name);
	rollOff = reader.readEnum(fe_rolloff_name);
	modulation = reader.readModulation();
	return reader.isValid();
}

QString DvbS2Transponder::toString() const
{
	DvbChannelStringWriter writer;
	writer.writeString(QLatin1String("S2"));
	writer.writeInt(frequency);
	writer.writePolarization(polarization);
	writer.writeInt(symbolRate);
	writer.writeEnum(fecRate, fe_code_rate_name, "FEC rate");
	writer.writeEnum(rollOff, fe_rolloff_name, "roll off factor");
	writer.writeModulation(modulation);
	return writer.getString();
}

bool DvbS2Transponder::corresponds(const DvbTransponder &transponder) const
{
	const DvbS2Transponder *dvbS2Transponder = transponder.as<DvbS2Transponder>();

	return ((dvbS2Transponder != NULL) &&
		(dvbS2Transponder->polarization == polarization) &&
		(qAbs(dvbS2Transponder->frequency - frequency) <= 2000));
}

bool DvbTTransponder::fromString(const QString &string)
{
	DvbChannelStringReader reader(string);
	reader.checkChar(QLatin1Char('T'));
	reader.readInt(frequency);
	bandwidthHz = reader.readBandwidth();
	fecRateHigh = reader.readEnum(fe_code_rate_name);
	fecRateLow = reader.readEnum(fe_code_rate_name);
	modulation = reader.readModulation();
	transmissionMode = reader.readTransmissionMode();
	guardInterval = reader.readEnum(fe_guard_interval_name);
	hierarchy = reader.readEnum(fe_hierarchy_name);
	return reader.isValid();
}

QString DvbTTransponder::toString() const
{
	DvbChannelStringWriter writer;
	writer.writeChar(QLatin1Char('T'));
	writer.writeInt(frequency);
	writer.writeBandwidth(bandwidthHz);
	writer.writeEnum(fecRateHigh, fe_code_rate_name, "FEC rate");
	writer.writeEnum(fecRateLow, fe_code_rate_name, "FEC rate");
	writer.writeModulation(modulation);
	writer.writeTransmissionMode(transmissionMode);
	writer.writeEnum(guardInterval, fe_guard_interval_name, "guard interval");
	writer.writeEnum(hierarchy, fe_hierarchy_name, "hierarchy");
	return writer.getString();
}

bool DvbTTransponder::corresponds(const DvbTransponder &transponder) const
{
	const DvbTTransponder *dvbTTransponder = transponder.as<DvbTTransponder>();

	return ((dvbTTransponder != NULL) &&
		(qAbs(dvbTTransponder->frequency - frequency) <= 2000000));
}

bool DvbT2Transponder::fromString(const QString &string)
{
	DvbChannelStringReader reader(string);
	reader.checkString(QLatin1String("T2"));
	reader.readInt(frequency);
	bandwidthHz = reader.readBandwidth();
	fecRateHigh = reader.readEnum(fe_code_rate_name);
	fecRateLow = reader.readEnum(fe_code_rate_name);
	modulation = reader.readModulation();
	transmissionMode = reader.readTransmissionMode();
	guardInterval = reader.readEnum(fe_guard_interval_name);
	hierarchy = reader.readEnum(fe_hierarchy_name);
	reader.readInt(streamId);
	return reader.isValid();
}

QString DvbT2Transponder::toString() const
{
	DvbChannelStringWriter writer;
	writer.writeString(QLatin1String("T2"));
	writer.writeInt(frequency);
	writer.writeBandwidth(bandwidthHz);
	writer.writeEnum(fecRateHigh, fe_code_rate_name, "FEC rate");
	writer.writeEnum(fecRateLow, fe_code_rate_name, "FEC rate");
	writer.writeModulation(modulation);
	writer.writeTransmissionMode(transmissionMode);
	writer.writeEnum(guardInterval, fe_guard_interval_name, "guard interval");
	writer.writeEnum(hierarchy, fe_hierarchy_name, "hierarchy");
	writer.writeInt(streamId);
	return writer.getString();
}

bool DvbT2Transponder::corresponds(const DvbTransponder &transponder) const
{
	const DvbT2Transponder *dvbT2Transponder = transponder.as<DvbT2Transponder>();

	return ((dvbT2Transponder != NULL) &&
		(qAbs(dvbT2Transponder->frequency - frequency) <= 2000000) &&
		(dvbT2Transponder->streamId == streamId));
}

bool AtscTransponder::fromString(const QString &string)
{
	DvbChannelStringReader reader(string);
	reader.checkChar(QLatin1Char('A'));
	reader.readInt(frequency);
	modulation = reader.readModulation();
	return reader.isValid();
}

QString AtscTransponder::toString() const
{
	DvbChannelStringWriter writer;
	writer.writeChar(QLatin1Char('A'));
	writer.writeInt(frequency);
	writer.writeModulation(modulation);
	return writer.getString();
}

bool AtscTransponder::corresponds(const DvbTransponder &transponder) const
{
	const AtscTransponder *atscTransponder = transponder.as<AtscTransponder>();

	return ((atscTransponder != NULL) &&
		(qAbs(atscTransponder->frequency - frequency) <= 2000000));
}

bool IsdbTTransponder::fromString(const QString &string)
{
	int layers;
	DvbChannelStringReader reader(string);
	reader.checkChar(QLatin1Char('I'));
	reader.readInt(frequency);
	bandwidthHz = reader.readBandwidth();
	transmissionMode = reader.readTransmissionMode();
	guardInterval = reader.readEnum(fe_guard_interval_name);
	partialReception = reader.readIsdbTFlag();
	soundBroadcasting = reader.readIsdbTFlag();
	reader.readInt(subChannelId);
	reader.readInt(sbSegmentCount);
	reader.readInt(subChannelId);

	reader.readInt(layers);
	for (int i = 0; i < 3; i ++) {
		if ((1 << i) & layers)
			layerEnabled[i] = true;
		else
			layerEnabled[i] = false;

		modulation[i] = reader.readModulation();
		fecRate[i] = reader.readEnum(fe_code_rate_name);
		reader.readInt(segmentCount[i]);
		interleaving[i] = reader.readIsdbTInterleaving();
	}

	// Sanity check: if no labels are enabled, enable them all
	if (!(layers & 7)) {
		layers = 7;
		for (int i = 0; i < 3; i ++) {
			layerEnabled[i] = true;
			modulation[i] = QAM_AUTO;
			fecRate[i] = FEC_AUTO;
			interleaving[i] = AUTO_INTERLEAVE;
			segmentCount[i] = 15;
		}
	}

	return reader.isValid();
}

QString IsdbTTransponder::toString() const
{
	int layers = 0;
	DvbChannelStringWriter writer;
	writer.writeChar(QLatin1Char('I'));
	writer.writeInt(frequency);
	writer.writeBandwidth(bandwidthHz);
	writer.writeTransmissionMode(transmissionMode);
	writer.writeEnum(guardInterval, fe_guard_interval_name, "guard interval");
	writer.writeIsdbTFlag(partialReception, "partial reception");
	writer.writeIsdbTFlag(soundBroadcasting, "sound broadcasting");
	writer.writeInt(subChannelId);
	writer.writeInt(sbSegmentCount);
	writer.writeInt(subChannelId);

	for (int i = 0; i < 3; i ++) {
		if (layerEnabled[i])
			layers |= 1 << i;
	}
	writer.writeInt(layers);

	for (int i = 0; i < 3; i ++) {
		writer.writeModulation(modulation[i]);
		writer.writeEnum(fecRate[i], fe_code_rate_name, "FEC rate");
		writer.writeInt(segmentCount[i]);
		writer.writeIsdbTInterleaving(interleaving[i]);
	}

	return writer.getString();
}

bool IsdbTTransponder::corresponds(const DvbTransponder &transponder) const
{
	const IsdbTTransponder *dvbTTransponder = transponder.as<IsdbTTransponder>();

	return ((dvbTTransponder != NULL) &&
		(qAbs(dvbTTransponder->frequency - frequency) <= 2000000));
}

bool DvbTransponder::corresponds(const DvbTransponder &transponder) const
{
	switch (data.transmissionType) {
	case DvbTransponderBase::Invalid:
		break;
	case DvbTransponderBase::DvbC:
		return as<DvbCTransponder>()->corresponds(transponder);
	case DvbTransponderBase::DvbS:
		return as<DvbSTransponder>()->corresponds(transponder);
	case DvbTransponderBase::DvbS2:
		return as<DvbS2Transponder>()->corresponds(transponder);
	case DvbTransponderBase::DvbT:
		return as<DvbTTransponder>()->corresponds(transponder);
	case DvbTransponderBase::DvbT2:
		return as<DvbT2Transponder>()->corresponds(transponder);
	case DvbTransponderBase::Atsc:
		return as<AtscTransponder>()->corresponds(transponder);
	case DvbTransponderBase::IsdbT:
		return as<IsdbTTransponder>()->corresponds(transponder);
	}

	return false;
}

QString DvbTransponder::toString() const
{
	switch (data.transmissionType) {
	case DvbTransponderBase::Invalid:
		break;
	case DvbTransponderBase::DvbC:
		return as<DvbCTransponder>()->toString();
	case DvbTransponderBase::DvbS:
		return as<DvbSTransponder>()->toString();
	case DvbTransponderBase::DvbS2:
		return as<DvbS2Transponder>()->toString();
	case DvbTransponderBase::DvbT:
		return as<DvbTTransponder>()->toString();
	case DvbTransponderBase::DvbT2:
		return as<DvbT2Transponder>()->toString();
	case DvbTransponderBase::Atsc:
		return as<AtscTransponder>()->toString();
	case DvbTransponderBase::IsdbT:
		return as<IsdbTTransponder>()->toString();
	}

	return QString();
}

int DvbTransponder::frequency()
{
	switch (data.transmissionType) {
	case DvbTransponderBase::Invalid:
		return 0;
	case DvbTransponderBase::DvbC:
		return as<DvbCTransponder>()->frequency;
	case DvbTransponderBase::DvbS:
		return as<DvbSTransponder>()->frequency;
	case DvbTransponderBase::DvbS2:
		return as<DvbS2Transponder>()->frequency;
	case DvbTransponderBase::DvbT:
		return as<DvbTTransponder>()->frequency;
	case DvbTransponderBase::DvbT2:
		return as<DvbT2Transponder>()->frequency;
	case DvbTransponderBase::Atsc:
		return as<AtscTransponder>()->frequency;
	case DvbTransponderBase::IsdbT:
		return as<IsdbTTransponder>()->frequency;
	}

	return 0;
}

DvbTransponder DvbTransponder::fromString(const QString &string)
{
	if (string.size() >= 2) {
		switch (string.at(0).unicode()) {
		case 'C': {
			DvbTransponder transponder(DvbTransponderBase::DvbC);

			if (transponder.as<DvbCTransponder>()->fromString(string)) {
				return transponder;
			}

			break;
		    }
		case 'S':
			if (string.at(1) != QLatin1Char('2')) {
				DvbTransponder transponder(DvbTransponderBase::DvbS);

				if (transponder.as<DvbSTransponder>()->fromString(string)) {
					return transponder;
				}
			} else {
				DvbTransponder transponder(DvbTransponderBase::DvbS2);

				if (transponder.as<DvbS2Transponder>()->fromString(string)) {
					return transponder;
				}
			}

			break;
		case 'T': {
			if (string.at(1) != QLatin1Char('2')) {
				DvbTransponder transponder(DvbTransponderBase::DvbT);

				if (transponder.as<DvbTTransponder>()->fromString(string)) {
					return transponder;
				}

				break;
			} else {
				DvbTransponder transponder(DvbTransponderBase::DvbT2);

				if (transponder.as<DvbT2Transponder>()->fromString(string)) {
					return transponder;
				}

				break;
			}
		    }
		case 'A': {
			DvbTransponder transponder(DvbTransponderBase::Atsc);

			if (transponder.as<AtscTransponder>()->fromString(string)) {
				return transponder;
			}

			break;
		    }
		case 'I': {
			DvbTransponder transponder(DvbTransponderBase::IsdbT);

			if (transponder.as<IsdbTTransponder>()->fromString(string)) {
				return transponder;
			}

			break;
		    }
		}
	}

	return DvbTransponder();
}
