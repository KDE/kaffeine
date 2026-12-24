/*
 * dvbscan.h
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

#ifndef DVBSCAN_H
#define DVBSCAN_H

#include <QThread>

#include "dvbchannel.h"

class DvbDevice;
class DvbLinuxDevice;

class DvbPreviewChannel : public DvbChannel
{
public:
	DvbPreviewChannel() : snr(QString::number(-1)) { }
	~DvbPreviewChannel() { }

	/*
	 * assigned when reading PMT
	 */

	// QString source;
	// DvbTransponder transponder;
	// int transportStreamId;
	// int pmtPid;
	// QByteArray pmtSectionData;
	// int serviceId;
	// int audioPid; // may be -1 (not present)
	// bool hasVideo;

	QString snr;

	/*
	 * assigned when reading SDT
	 */

	// QString name;
	// int networkId; // may be -1 (not present); ATSC meaning: source id
	// bool isScrambled;
	QString provider;

	/*
	 * virtual channel number, if present
	 */
	QString vchannel;

	/*
	 * assigned when adding channel to the main list
	 */

	// int number;
};

class DvbScanTableReader : public QObject
{
	Q_OBJECT

public:
	DvbScanTableReader(DvbLinuxDevice *device_, const QString &source_,
			   const DvbTransponder &transponder_, bool useOtherNit_);

	/* set before each queued readTables() call */
	QString snrText;
	DvbTransponder transponder;
	bool readNit;
	unsigned timeoutMultiply;
	QList<DvbTransponder> nitTransponders;

public slots:
	void readTables();

signals:
	void tablesRead(const QList<DvbPreviewChannel> &channels);

private:
	DvbLinuxDevice *device;
	QString source;
	bool useOtherNit;
};

class DvbScan : public QObject
{
	Q_OBJECT
public:
	DvbScan(DvbDevice *device_, const QString &source_, const DvbTransponder &transponder_, bool useOtherNit);
	DvbScan(DvbDevice *device_, const QString &source_,
		const QList<DvbTransponder> &transponders_, bool useOtherNit);
	DvbScan(DvbDevice *device_, const QString &source_, const QString &autoScanSource, bool useOtherNit);
	~DvbScan();

	void start();

signals:
	void foundChannels(const QList<DvbPreviewChannel> &channels);
	void scanProgress(int percentage);
	void scanFinished();

private slots:
	void deviceStateChanged();

private:
	enum State
	{
		ScanTune,
		ScanTuning,
		ScanTables
	};

	void updateState();
	void startTableRead();
	void onTablesRead(const QList<DvbPreviewChannel> &channels);
	QString snrText() const;

	DvbDevice *device;
	QString source;
	DvbTransponder transponder;
	bool isLive;
	bool isAuto;
	bool useOtherNit;

	// only used if isLive is false
	QList<DvbTransponder> transponders;
	int transponderIndex;

	State state;

	DvbBackendDevice::Scale scale;
	float snr;

	QThread *tableThread;
	DvbScanTableReader *tableReader;
};

#endif /* DVBSCAN_H */
