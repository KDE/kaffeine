/*
 * convertscanfiles.cpp
 *
 * Copyright (C) 2008-2011 Christoph Pfister <christophpfister@gmail.com>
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

#include <QDebug>
#if QT_VERSION < 0x050500
# define qInfo qDebug
#endif

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDate>
#include <QDir>
#include <QHash>
#include <QLoggingCategory>
#include <QRegularExpression>

#include "../src/dvb/dvbtransponder.h"

Q_LOGGING_CATEGORY(logDvb, "kaffeine.dvb")

static bool debugNotices = false;
static int issueCount = 0;
static int suppressedNoticeCount = 0;
static int transponderCount = 0;

static void autoNotice(const char *what, const QString &fileName)
{
	if (debugNotices) {
		qWarning() << "Warning:" << QLatin1String(what) << "== AUTO in file" << fileName;
	} else {
		++suppressedNoticeCount;
	}
}

// Mark fallthoughs to shut up gcc 7 warnings
#ifndef __GNUC__
	#define FALLTHROUGH
#else
#  if __GNUC__ <= 6
	#define FALLTHROUGH
#  else
	#define FALLTHROUGH __attribute__ ((fallthrough));
#  endif
#endif

static QString kaffeineModulation(const QString &modulation)
{
	static const QHash<QString, QString> tokens = {
		{ "QPSK", "QPSK" },
		{ "DQPSK", "DQPSK" },
		{ "QAM/16", "QAM16" },
		{ "QAM/32", "QAM32" },
		{ "QAM/64", "QAM64" },
		{ "QAM/128", "QAM128" },
		{ "QAM/256", "QAM256" },
		{ "QAM/1024", "QAM1024" },
		{ "QAM/4096", "QAM4096" },
		{ "QAM/4_NR", "QAM4_NR" },
		{ "QAM/AUTO", "AUTO" },
		{ "VSB/8", "8VSB" },
		{ "VSB/16", "16VSB" },
		{ "PSK/8", "8PSK" },
		{ "APSK/16", "16APSK" },
		{ "APSK/32", "32APSK" },
		{ "APSK/8_L", "8APSK_L" },
		{ "APSK/16_L", "16APSK_L" },
		{ "APSK/32_L", "32APSK_L" },
		{ "APSK/64", "64APSK" },
		{ "APSK/64_L", "64APSK_L" }
	};

	return tokens.value(modulation, modulation);
}

static QString fecToken(const QString &value)
{
	// The scan tables use "None" and "Auto" for unspecified FEC rates;
	// the reader only knows the upper-case tokens.
	if ((value == QLatin1String("None")) || (value == QLatin1String("Auto"))) {
		return QLatin1String("AUTO");
	}

	return value;
}

class NumericalLessThan
{
public:
	bool operator()(const QString &x, const QString &y)
	{
		int i = 0;

		while (true) {
			if ((i == x.length()) || (i == y.length())) {
				return x.length() < y.length();
			}

			if (x.at(i) != y.at(i)) {
				break;
			}

			++i;
		}

		int xIndex = x.indexOf(' ', i);

		if (xIndex == -1) {
			xIndex = x.length();
		}

		int yIndex = y.indexOf(' ', i);

		if (yIndex == -1) {
			yIndex = y.length();
		}

		if (xIndex != yIndex) {
			return xIndex < yIndex;
		} else {
			return x.at(i) < y.at(i);
		}
	}
};

class parseDvbv5
{
public:
	bool parseInputLine(QString line);
	void resetParser();
	QString outputLine();
	parseDvbv5(QString name);
	int getPos();
	bool hasTransponder;
	DvbTransponderBase::TransmissionType type;

private:
	QString name;

	int lineno;

	QString delsys = "";
	QString frq = "";
	QString modulation = "";
	QString symbolRate = "";
	QString fec = "";
	QString polar = "";
	QString inversion = "";
	QString rollOff = "";
	QString plscode = "";
	QString plsmode = "";
	QString bandwidth = "";
	QString fec_hi = "";
	QString fec_lo = "";
	QString t_mode = "";
	QString g_interval = "";
	QString hierarchy = "";

	// ISDB-T specific fields

	QString isdbtLayerEnabled = "";
	QString isdbtPartialReception = "";
	QString isdbtSb = "";
	QString isdbtSbSubchId = "";
	QString isdbtSbSegIdx = "";
	QString isdbtSbSegCount = "";
	QString isdbtLayerAFec = "";
	QString isdbtLayerAModulation = "";
	QString isdbtLayerASegCount = "";
	QString isdbtLayerAInterleaving = "";
	QString isdbtLayerBFec = "";
	QString isdbtLayerBModulation = "";
	QString isdbtLayerBSegCount = "";
	QString isdbtLayerBInterleaving = "";
	QString isdbtLayerCFec = "";
	QString isdbtLayerCModulation = "";
	QString isdbtLayerCSegCount = "";
	QString isdbtLayerCInterleaving = "";
	int isdbtLayers = 0;
	int streamid = 0;
};

int parseDvbv5::getPos()
{
	return lineno;
};

parseDvbv5::parseDvbv5(QString name)
{
	type = DvbTransponderBase::Invalid;
	hasTransponder = false;

	this->name = name;

	lineno = 0;
};

void parseDvbv5::resetParser()
{
	delsys = "";
	frq = "";
	modulation = "";
	symbolRate = "";
	fec = "";
	polar = "";
	inversion = "";
	rollOff = "";
	plscode = "";
	plsmode = "";
	bandwidth = "";
	fec_hi = "";
	fec_lo = "";
	t_mode = "";
	g_interval = "";
	hierarchy = "";

	isdbtLayerEnabled = "";
	isdbtPartialReception = "";
	isdbtSb = "";
	isdbtSbSubchId = "";
	isdbtSbSegIdx = "";
	isdbtSbSegCount = "";
	isdbtLayerAFec = "";
	isdbtLayerAModulation = "";
	isdbtLayerASegCount = "";
	isdbtLayerAInterleaving = "";
	isdbtLayerBFec = "";
	isdbtLayerBModulation = "";
	isdbtLayerBSegCount = "";
	isdbtLayerBInterleaving = "";
	isdbtLayerCFec = "";
	isdbtLayerCModulation = "";
	isdbtLayerCSegCount = "";
	isdbtLayerCInterleaving = "";
	isdbtLayers = 0;
	streamid = 0;
}

bool parseDvbv5::parseInputLine(QString line)
{
	lineno++;

	QRegularExpression rejex = QRegularExpression("^\\s*\\[(.*)]");
	if (line.contains(rejex)) {
		bool oldHasTransponder = hasTransponder;
		hasTransponder = true;
		return oldHasTransponder;
	}

	int pos = line.indexOf('#');

	if (pos != -1) {
		while ((pos > 0) && (line[pos - 1] == ' ')) {
			--pos;
		}

		line.truncate(pos);
	}

	if (line.isEmpty()) {
		return false;
	}

	if (line.contains("DELIVERY_SYSTEM")) {
		delsys = line.split(" = ")[1];
		if (!delsys.compare("ATSC", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::Atsc;
		} else if (!delsys.compare("DVBC/ANNEX_A", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::DvbC;
		} else if (!delsys.compare("DVBC/ANNEX_B", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::Atsc;
		} else if (!delsys.compare("DVBS", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::DvbS;
		} else if (!delsys.compare("DVBS2", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::DvbS2;
		} else if (!delsys.compare("DVBT", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::DvbT;
		} else if (!delsys.compare("DVBT2", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::DvbT2;
		} else if (!delsys.compare("ISDBT", Qt::CaseInsensitive)) {
			type = DvbTransponderBase::IsdbT;
		} else {
			type = DvbTransponderBase::Invalid;
		}
		return false;
	}
	if (line.contains("FREQUENCY = ")) {
		frq = line.split(" = ")[1];
		return false;
	}
	if (line.contains("INNER_FEC")) {
		fec = fecToken(line.split(" = ")[1]);
		return false;
	}
	if (line.contains("SYMBOL_RATE")) {
		symbolRate = line.split(" = ")[1];
		return false;
	}
	if (line.contains("MODULATION")) {
		modulation = line.split(" = ")[1];
		return false;
	}
	if (line.contains("POLARIZATION")) {
		polar = line.split(" = ")[1];
		return false;
	}
	if (line.contains("INVERSION")) {
		inversion = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ROLLOFF")) {
		rollOff = line.split(" = ")[1];
		return false;
	}
	if (line.contains("STREAM_ID")) {
		streamid = line.split(" = ")[1].toInt();
		return false;
	}
	if (line.contains("PLS_CODE")) {
		plscode = line.split(" = ")[1];
		return false;
	}
	if (line.contains("PLS_MODE")) {
		plsmode = line.split(" = ")[1];
		return false;
	}
	if (line.contains("BANDWIDTH_HZ")) {
		QString value = line.split(" = ")[1];

		// A bandwidth of 0 is not a real value; leave it unset so the
		// output uses AUTO.
		if (value != QLatin1String("0")) {
			bandwidth = value;
		}

		return false;
	}
	if (line.contains("TRANSMISSION_MODE")) {
		t_mode = line.split(" = ")[1];
		return false;
	}
	if (line.contains("CODE_RATE_HP")) {
		fec_hi = fecToken(line.split(" = ")[1]);
		return false;
	}
	if (line.contains("CODE_RATE_LP")) {
		fec_lo = fecToken(line.split(" = ")[1]);
		return false;
	}
	if (line.contains("HIERARCHY")) {
		hierarchy = line.split(" = ")[1];
		return false;
	}
	if (line.contains("GUARD_INTERVAL")) {
		g_interval = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ISDBT_LAYER_ENABLED")) {
		isdbtLayerEnabled = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ISDBT_PARTIAL_RECEPTION")) {
		isdbtPartialReception = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ISDBT_SOUND_BROADCASTING")) {
		isdbtSb = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ISDBT_SB_SUBCHANNEL_ID")) {
		isdbtSbSubchId = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ISDBT_SB_SEGMENT_IDX")) {
		isdbtSbSegIdx = line.split(" = ")[1];
		return false;
	}
	if (line.contains("ISDBT_SB_SEGMENT_COUNT")) {
		isdbtSbSegCount = line.split(" = ")[1];
		return false;
	}
	// Layer A
	if (line.contains("ISDBT_LAYERA_FEC")) {
		isdbtLayerAFec = line.split(" = ")[1];
		isdbtLayers |= 1;
		return false;
	}
	if (line.contains("ISDBT_LAYERA_MODULATION")) {
		isdbtLayerAModulation = line.split(" = ")[1];
		isdbtLayers |= 1;
		return false;
	}
	if (line.contains("ISDBT_LAYERA_SEGMENT_COUNT")) {
		isdbtLayerASegCount = line.split(" = ")[1];
		isdbtLayers |= 1;
		return false;
	}
	if (line.contains("ISDBT_LAYERA_TIME_INTERLEAVING")) {
		isdbtLayerAInterleaving = line.split(" = ")[1];
		isdbtLayers |= 1;
		return false;
	}
	// Layer B
	if (line.contains("ISDBT_LAYERB_FEC")) {
		isdbtLayerBFec = line.split(" = ")[1];
		isdbtLayers |= 2;
		return false;
	}
	if (line.contains("ISDBT_LAYERB_MODULATION")) {
		isdbtLayerBModulation = line.split(" = ")[1];
		isdbtLayers |= 2;
		return false;
	}
	if (line.contains("ISDBT_LAYERB_SEGMENT_COUNT")) {
		isdbtLayerBSegCount = line.split(" = ")[1];
		isdbtLayers |= 2;
		return false;
	}
	if (line.contains("ISDBT_LAYERB_TIME_INTERLEAVING")) {
		isdbtLayerBInterleaving = line.split(" = ")[1];
		isdbtLayers |= 2;
		return false;
	}
	// Layer C
	if (line.contains("ISDBT_LAYERC_FEC")) {
		isdbtLayerCFec = line.split(" = ")[1];
		isdbtLayers |= 4;
		return false;
	}
	if (line.contains("ISDBT_LAYERC_MODULATION")) {
		isdbtLayerCModulation = line.split(" = ")[1];
		isdbtLayers |= 4;
		return false;
	}
	if (line.contains("ISDBT_LAYERC_SEGMENT_COUNT")) {
		isdbtLayerCSegCount = line.split(" = ")[1];
		isdbtLayers |= 4;
		return false;
	}
	if (line.contains("ISDBT_LAYERC_TIME_INTERLEAVING")) {
		isdbtLayerCInterleaving = line.split(" = ")[1];
		isdbtLayers |= 4;
		return false;
	}
	if (line.contains("SERVICE_ID") || line.contains("VIDEO_PID")
	    || line.contains("AUDIO_PID") || line.contains("PID_")) {
		// Service metadata has no scantable representation; skip it
		// silently instead of warning about every line.
		return false;
	}
	++issueCount;
	qWarning() << "Can't parse line" << lineno << ":" << line << " for " << name;
	return false;
};


QString parseDvbv5::outputLine()
{
	QString line = "";

	if (frq.isEmpty()) {
		++issueCount;
		qWarning() << "frequency is empty  in pos "
				<< lineno << " file" << name;
		return line;
	}

	switch (type) {
	case DvbTransponderBase::Invalid:
		if (!hasTransponder)
			return "";
		++issueCount;
		qWarning() << "Invalid transponder type in pos "
				<< lineno << " file" << name;
		return line;
	case DvbTransponderBase::DvbC: {
		if (symbolRate.isEmpty()) {
			++issueCount;
			qWarning() << "No symbol rate in pos "
					<< lineno << " file" << name;
			return line;
		}
		if (modulation.isEmpty()) {
			++issueCount;
			qWarning() << "No symbol rate in pos "
					<< lineno << " file" << name;
			return line;
		}
		line = "C " + frq + ' ' + symbolRate + ' ' + fec + ' ' + kaffeineModulation(modulation);
		return line;
	}
	case DvbTransponderBase::DvbS: {
		if (rollOff.isEmpty() && (modulation.isEmpty() || !modulation.compare("QPSK"))) {
			line = "S " + frq + ' ' + polar[0] + ' ' + symbolRate + ' ' + fec;
			return line;
		}
		type = DvbTransponderBase::DvbS2;

		// Fall through DVB-S2 handling
		FALLTHROUGH
	}
	case DvbTransponderBase::DvbS2: {
		if (rollOff.isEmpty())
			rollOff = "25";

		if (modulation.isEmpty()) {
			modulation = "AUTO";
		}

		line = "S2 " + frq + ' ' + polar[0] + ' ' + symbolRate + ' ' + fec + ' ' + rollOff + ' ' + kaffeineModulation(modulation);

		return line;
	}
	case DvbTransponderBase::DvbT: {
		line = "T " + frq;
		if (!bandwidth.isEmpty()) {
			int number = bandwidth.toInt();
			number = number / 1000000;
			line += ' ' + QString::number(number) + "MHz";
		} else {
			line += " AUTO";
		}
		if (!fec_hi.isEmpty()) {
			line += ' ' + fec_hi;
		} else {
			line += " AUTO";
		}
		if (!fec_lo.isEmpty()) {
			line += ' ' + fec_lo;
		} else {
			line += " AUTO";
		}
		if (!modulation.isEmpty()) {
			line += ' ' + kaffeineModulation(modulation);
		} else {
			line += " AUTO";
		}
		if (!t_mode.isEmpty()) {
			line += ' ' + t_mode.replace('K', 'k');
		} else {
			line += " AUTO";
		}
		if (!g_interval.isEmpty()) {
			line += ' ' + g_interval;
		} else {
			line += " AUTO";
		}
		if (!hierarchy.isEmpty()) {
			line += ' ' + hierarchy;
		} else {
			line += " AUTO";
		}
		return line;
	}
	case DvbTransponderBase::DvbT2: {
		line = "T2 " + frq;
		if (!bandwidth.isEmpty()) {
			int number = bandwidth.toInt();
			number = number / 1000000;
			line += ' ' + QString::number(number) + "MHz";
		}
		if (!fec_hi.isEmpty()) {
			line += ' ' + fec_hi;
		} else {
			line += " AUTO";
		}
		if (!fec_lo.isEmpty()) {
			line += ' ' + fec_lo;
		} else {
			line += " AUTO";
		}
		if (!modulation.isEmpty()) {
			line += ' ' + kaffeineModulation(modulation);
		} else {
			line += " AUTO";
		}
		if (!t_mode.isEmpty()) {
			line += ' ' + t_mode.replace('K', 'k');
		} else {
			line += " AUTO";
		}
		if (!g_interval.isEmpty()) {
			line += ' ' + g_interval;
		} else {
			line += " AUTO";
		}
		if (!hierarchy.isEmpty()) {
			line += ' ' + hierarchy;
		} else {
			line += " AUTO";
		}
		line += ' ' + QString::number(streamid);
		return line;
	}
	case DvbTransponderBase::Atsc: {
		line = "A " + frq;
		if (!modulation.isEmpty()) {
			line += ' ' + kaffeineModulation(modulation);
		} else {
			line += " AUTO";
		}
		return line;
	}
	case DvbTransponderBase::IsdbT: {
		line = "I " + frq;
		if (!bandwidth.isEmpty()) {
			int number = bandwidth.toInt();
			number = number / 1000000;
			line += ' ' + QString::number(number) + "MHz";
		} else {
			line += " 6MHz";
		}
		if (!t_mode.isEmpty()) {
			line += ' ' + t_mode.replace('K', 'k');
		} else {
			line += " AUTO";
		}
		if (!g_interval.isEmpty()) {
			line += ' ' + g_interval;
		} else {
			line += " AUTO";
		}
		if (!isdbtPartialReception.isEmpty()) {
			line += ' ' + isdbtPartialReception;
		} else {
			line += " AUTO";
		}
		if (!isdbtSb.isEmpty()) {
			line += ' ' + isdbtSb;
		} else {
			line += " AUTO";
		}
		if (!isdbtSbSubchId.isEmpty()) {
			line += ' ' + isdbtSbSubchId;
		} else {
			line += " AUTO";
		}
		if (!isdbtSbSegCount.isEmpty()) {
			line += ' ' + isdbtSbSegCount;
		} else {
			line += " AUTO";
		}
		if (!isdbtSbSegIdx.isEmpty()) {
			line += ' ' + isdbtSbSegIdx;
		} else {
			line += " AUTO";
		}

		line += ' ' + QString::number(isdbtLayers);

		// Layer A
		if (!isdbtLayerAModulation.isEmpty()) {
			line += ' ' + kaffeineModulation(isdbtLayerAModulation);
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerAFec.isEmpty()) {
			line += ' ' + isdbtLayerAFec;
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerASegCount.isEmpty()) {
			line += ' ' + isdbtLayerASegCount;
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerAInterleaving.isEmpty()) {
			line += ' ' + isdbtLayerAInterleaving;
		} else {
			line += " AUTO";
		}
		// Layer B
		if (!isdbtLayerBModulation.isEmpty()) {
			line += ' ' + kaffeineModulation(isdbtLayerBModulation);
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerBFec.isEmpty()) {
			line += ' ' + isdbtLayerBFec;
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerBSegCount.isEmpty()) {
			line += ' ' + isdbtLayerBSegCount;
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerBInterleaving.isEmpty()) {
			line += ' ' + isdbtLayerBInterleaving;
		} else {
			line += " AUTO";
		}
		// Layer C
		if (!isdbtLayerCModulation.isEmpty()) {
			line += ' ' + kaffeineModulation(isdbtLayerCModulation);
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerCFec.isEmpty()) {
			line += ' ' + isdbtLayerCFec;
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerCSegCount.isEmpty()) {
			line += ' ' + isdbtLayerCSegCount;
		} else {
			line += " AUTO";
		}
		if (!isdbtLayerCInterleaving.isEmpty()) {
			line += ' ' + isdbtLayerCInterleaving;
		} else {
			line += " AUTO";
		}
		return line;
	}
	}

	return line;
}

static QString parseLine(DvbTransponderBase::TransmissionType type, const QString &line, const QString &fileName)
{
	switch (type) {
	case DvbTransponderBase::Invalid:
		break;
	case DvbTransponderBase::DvbC: {
		DvbCTransponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}
		if (transponder.modulation == QAM_AUTO) {
			autoNotice("modulation", fileName);
		}

		// An explicit FEC rate is legacy; NONE/AUTO are both fine.
		if (transponder.fecRate != FEC_NONE && transponder.fecRate != FEC_AUTO) {
			++issueCount;
			qWarning() << "Warning: fec rate != NONE in file" << fileName;
		}
		return transponder.toString();
	    }
	case DvbTransponderBase::DvbS: {
		DvbSTransponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}
		if (transponder.fecRate == FEC_NONE) {
			++issueCount;
			qWarning() << "Warning: fec rate == NONE in file" << fileName;
		}
		// fecRate == AUTO is ok

		return transponder.toString();
	    }
	case DvbTransponderBase::DvbS2: {
		DvbS2Transponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}
		if (transponder.fecRate == FEC_NONE) {
			++issueCount;
			qWarning() << "Warning: fec rate == NONE in file" << fileName;
		}
		// fecRate == AUTO is ok

		return transponder.toString();
	}
	case DvbTransponderBase::DvbT2: {
		DvbT2Transponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}
		return transponder.toString();
	    }
	case DvbTransponderBase::DvbT: {
		DvbTTransponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}
		if (transponder.bandwidthHz == AUTO_BANDWIDTH) {
			autoNotice("bandwidth", fileName);
		}

		if ((transponder.modulation == QAM_AUTO) && !fileName.startsWith(QLatin1String("auto-"))) {
			autoNotice("modulation", fileName);
		}

		if (transponder.fecRateHigh == FEC_NONE) {
			++issueCount;
			qWarning() << "Warning: fec rate high == NONE in file" << fileName;
		}

		// fecRateHigh == AUTO is ok

		if (transponder.fecRateLow != FEC_NONE && transponder.fecRateLow != FEC_AUTO) {
			++issueCount;
			qWarning() << "Warning: fec rate low != NONE in file" << fileName;
		}

		if ((transponder.transmissionMode == TRANSMISSION_MODE_AUTO) && !fileName.startsWith(QLatin1String("auto-"))) {
			autoNotice("transmission mode", fileName);
		}

		if ((transponder.guardInterval == GUARD_INTERVAL_AUTO) && !fileName.startsWith(QLatin1String("auto-"))) {
			autoNotice("guard interval", fileName);
		}

		if (transponder.hierarchy != HIERARCHY_NONE && transponder.hierarchy != HIERARCHY_AUTO) {
			++issueCount;
			qWarning() << "Warning: hierarchy != NONE in file" << fileName;
		}
		return transponder.toString();
	    }
	case DvbTransponderBase::Atsc: {
		AtscTransponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}
		if (transponder.modulation == QAM_AUTO) {
			autoNotice("modulation", fileName);
		}
		return transponder.toString();
	    }
	case DvbTransponderBase::IsdbT: {
		IsdbTTransponder transponder;

		if (!transponder.fromString(line)) {
			break;
		}

		return transponder.toString();
	    }
	}

	return QString();
}

static void readScanDirectory(QTextStream &out, const QString &path)
{
	QDir dir;

	dir.setPath(path);
	if (!dir.exists()) {
		qCritical() << "Error: can't open directory" << dir.path();
		return;
	}

	foreach (const QString &fileName, dir.entryList(QDir::Files, QDir::Name)) {
		QFile file(dir.filePath(fileName));

		if (!file.open(QIODevice::ReadOnly)) {
			++issueCount;
			qCritical() << "Error: can't open file" << file.fileName();
			return;
		}

		QTextStream stream(&file);
		QList<QString> transponders;
		QString name = dir.dirName() + '/' + fileName;

		parseDvbv5 parser(name);

		while (!stream.atEnd()) {
			QString line = stream.readLine();

			if (!parser.parseInputLine(line) && !stream.atEnd())
				continue;

			if (!parser.hasTransponder)
				continue;

			QString parsedLine = parser.outputLine();
			parser.resetParser();

			QString string = parseLine(parser.type, parsedLine, fileName);

			if (string.isEmpty()) {
				++issueCount;
				qCritical() << "Error: can't parse Transponder pos " << parser.getPos() << "line" << parsedLine << "in file" << name;
				continue;
			}

			// reduce multiple spaces to one space

			for (int i = 1; i < parsedLine.length(); ++i) {
				if (parsedLine.at(i - 1) != ' ') {
					continue;
				}

				if (parsedLine.at(i) == ' ') {
					parsedLine.remove(i, 1);
					--i;
				}
			}
			if (parsedLine.at(parsedLine.length() - 1) == ' ') {
					parsedLine.remove(parsedLine.length() - 1, 1);
			}

			if (parsedLine != string) {
				++issueCount;
				qWarning() << "Warning: suboptimal representation:";
				qWarning() << parsedLine << "<-->";
				qWarning() << string << "in file" << name;
			}

			++transponderCount;
			transponders.append(string);
		}

		if (transponders.isEmpty()) {
			++issueCount;
			qWarning() << "Warning: no transponder found in file" << name;
			continue;
		}

		if (parser.type == DvbTransponderBase::DvbS ||
		    parser.type == DvbTransponderBase::DvbS2) {
			// use upper case for orbital position
			name[name.size() - 1] = name.at(name.size() - 1).toUpper();

			QString source = name;
			source.remove(0, source.lastIndexOf('-') + 1);

			bool ok = false;

			if (source.endsWith('E')) {
				source.chop(1);
				source.toDouble(&ok);
			} else if (source.endsWith('W')) {
				source.chop(1);
				source.toDouble(&ok);
			}

			if (!ok) {
				++issueCount;
				qWarning() << "Warning: invalid orbital position for file" << name;
			}
		}

		out << '[' << name << "]\n";

		std::sort(transponders.begin(), transponders.end(), NumericalLessThan());

		foreach (const QString &transponder, transponders) {
			out << transponder << '\n';
		}
	}
}

int main(int argc, char *argv[])
{
	// QCoreApplication is needed for proper file name handling
	QCoreApplication app(argc, argv);

	QCommandLineParser parser;
	parser.setApplicationDescription("Convert linuxtv.org scan tables to a Kaffeine scantable.dvb");
	parser.addHelpOption();
	parser.addOption({{QChar('d'), "debug"}, "show per-entry AUTO notices (suppressed by default)"});
	parser.addPositionalArgument("scan-dir", "dtv-scan-tables tree directory");
	parser.addPositionalArgument("output-file", "scantable output file");
	parser.process(app);

	if (parser.positionalArguments().size() != 2) {
		qCritical() << "Syntax: convertscanfiles [-d] <scan file dir> <output file>";
		return 1;
	}

	debugNotices = parser.isSet(QStringLiteral("debug"));

	QByteArray data;
	QTextStream out(&data);

	out << "# this file is automatically generated from https://linuxtv.org/downloads/dtv-scan-tables\n";
	out << "[date]\n";
	out << QDate::currentDate().toString(Qt::ISODate) << '\n';

	QString path = parser.positionalArguments().at(0);

	readScanDirectory(out, path + "/dvb-c");
	readScanDirectory(out, path + "/dvb-s");
	readScanDirectory(out, path + "/dvb-t");
	readScanDirectory(out, path + "/atsc");
	readScanDirectory(out, path + "/isdb-t");

	out.flush();

	QFile file(parser.positionalArguments().at(1));

	if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		qCritical() << "Error: can't open file" << file.fileName();
		return 1;
	}

	file.write(data);

	QFile compressedFile(parser.positionalArguments().at(1) + ".qz");

	if (!compressedFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
		qCritical() << "Error: can't open file" << compressedFile.fileName();
		return 1;
	}

	compressedFile.write(qCompress(data, 9));

	QTextStream(stdout) << "summary: transponders=" << transponderCount
			    << " issues=" << issueCount
			    << " suppressed-notices=" << suppressedNoticeCount
			    << (debugNotices ? QString() : QStringLiteral(" (use -d to see them)"))
			    << Qt::endl;

	return 0;
}
