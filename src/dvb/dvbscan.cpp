/*
 * dvbscan.cpp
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

#include "../log.h"

#include <fcntl.h>
#include <stdint.h>

#include <QFile>
#include <QThread>

#include "dvbdevice.h"
#include "dvbscan.h"
#include "dvbsi.h"
#include "dvbdevice_linux.h"

#include <frontend.h>
#include <libdvbv5/desc_service.h>
#include <libdvbv5/dvb-file.h>
#include <libdvbv5/dvb-scan.h>
#include <libdvbv5/nit.h>
#include <libdvbv5/pat.h>
#include <libdvbv5/sdt.h>

DvbScan::DvbScan(DvbDevice *device_, const QString &source_, const DvbTransponder &transponder_, bool useOtherNit_) :
	device(device_), source(source_), transponder(transponder_), isLive(true), isAuto(false), useOtherNit(useOtherNit_),
	transponderIndex(-1), state(ScanTune), tableThread(nullptr), tableReader(nullptr)
{
	qCDebug(logDvb, "Use other NIT is %s", useOtherNit ? "enabled" : "disabled");
}

DvbScan::DvbScan(DvbDevice *device_, const QString &source_,
	const QList<DvbTransponder> &transponders_, bool useOtherNit_) : device(device_), source(source_),
	isLive(false), isAuto(false), useOtherNit(useOtherNit_), transponders(transponders_), transponderIndex(0),
	state(ScanTune), tableThread(nullptr), tableReader(nullptr)
{
	qCDebug(logDvb, "Use other NIT is %s", useOtherNit ? "enabled" : "disabled");
}

DvbScan::DvbScan(DvbDevice *device_, const QString &source_, const QString &autoScanSource, bool useOtherNit_) :
	device(device_), source(source_), isLive(false), isAuto(true), useOtherNit(useOtherNit_), transponderIndex(0),
	state(ScanTune), tableThread(nullptr), tableReader(nullptr)
{
	qCDebug(logDvb, "Use other NIT is %s", useOtherNit ? "enabled" : "disabled");

	// Seek for DVB-T transponders

	if ((autoScanSource == QLatin1String("AUTO-T-Normal")) ||
	    (autoScanSource == QLatin1String("AUTO-T-Offsets")) ||
	    (autoScanSource == QLatin1String("AUTO-T2-Normal")) ||
	    (autoScanSource == QLatin1String("AUTO-T2-Offsets"))) {
		bool offsets = (autoScanSource == QLatin1String("AUTO-T-Offsets")) || (autoScanSource == QLatin1String("AUTO-T2-Offsets"));

		for (int frequency = 177500000; frequency <= 226500000; frequency += 7000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
			DvbTTransponder *dvbTTransponder = currentTransponder.as<DvbTTransponder>();
			dvbTTransponder->frequency = frequency;
			dvbTTransponder->bandwidthHz = 7000000;
			dvbTTransponder->modulation = QAM_AUTO;
			dvbTTransponder->fecRateHigh = FEC_AUTO;
			dvbTTransponder->fecRateLow = FEC_NONE;
			dvbTTransponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			dvbTTransponder->guardInterval = GUARD_INTERVAL_AUTO;
			dvbTTransponder->hierarchy = HIERARCHY_NONE;
			transponders.append(currentTransponder);
		}

		for (int frequency = 474000000; frequency <= 858000000; frequency += 8000000) {
			for (int i = 0; i < 3; ++i) {
				if ((i != 0) && (!offsets)) {
					break;
				}

				int offset = 0;

				if (i == 1) {
					offset = -167000;
				} else if (i == 2) {
					offset = 167000;
				}

				DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
				DvbTTransponder *dvbTTransponder =
					currentTransponder.as<DvbTTransponder>();
				dvbTTransponder->frequency = frequency + offset;
				dvbTTransponder->bandwidthHz = 8000000;
				dvbTTransponder->modulation = QAM_AUTO;
				dvbTTransponder->fecRateHigh = FEC_AUTO;
				dvbTTransponder->fecRateLow = FEC_NONE;
				dvbTTransponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbTTransponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbTTransponder->hierarchy = HIERARCHY_NONE;
				transponders.append(currentTransponder);
			}
		}
	} else if ((autoScanSource == QLatin1String("AUTO-T-Australia")) ||
		   (autoScanSource == QLatin1String("AUTO-T2-Australia"))) {
		for (int frequency = 177500000; frequency <= 226500000; frequency += 7000000) {
			for (int i = 0; i < 2; ++i) {
				int offset = 0;

				if (i == 1) {
					offset = 125000;
				}

				DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
				DvbTTransponder *dvbTTransponder =
					currentTransponder.as<DvbTTransponder>();
				dvbTTransponder->frequency = frequency + offset;
				dvbTTransponder->bandwidthHz = 7000000;
				dvbTTransponder->modulation = QAM_AUTO;
				dvbTTransponder->fecRateHigh = FEC_AUTO;
				dvbTTransponder->fecRateLow = FEC_NONE;
				dvbTTransponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbTTransponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbTTransponder->hierarchy = HIERARCHY_NONE;
				transponders.append(currentTransponder);
			}
		}

		for (int frequency = 529500000; frequency <= 816500000; frequency += 7000000) {
			for (int i = 0; i < 2; ++i) {
				int offset = 0;

				if (i == 1) {
					offset = 125000;
				}

				DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
				DvbTTransponder *dvbTTransponder =
					currentTransponder.as<DvbTTransponder>();
				dvbTTransponder->frequency = frequency + offset;
				dvbTTransponder->bandwidthHz = 7000000;
				dvbTTransponder->modulation = QAM_AUTO;
				dvbTTransponder->fecRateHigh = FEC_AUTO;
				dvbTTransponder->fecRateLow = FEC_NONE;
				dvbTTransponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbTTransponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbTTransponder->hierarchy = HIERARCHY_NONE;
				transponders.append(currentTransponder);
			}
		}
	} else if ((autoScanSource == QLatin1String("AUTO-T-Italy")) ||
		   (autoScanSource == QLatin1String("AUTO-T2-Italy"))) {
		static const int italyVhf[] = { 177500000, 186000000, 194500000, 203500000,
						212500000, 219500000, 226500000 };

		for (unsigned i = 0; i < (sizeof(italyVhf) / sizeof(italyVhf[0])); ++i) {
			for (int j = 0; j < 2; ++j) {
				DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
				DvbTTransponder *dvbTTransponder =
					currentTransponder.as<DvbTTransponder>();
				dvbTTransponder->frequency = italyVhf[i];
				dvbTTransponder->bandwidthHz = ((j == 0) ?
					7000000 :
					8000000);
				dvbTTransponder->modulation = QAM_AUTO;
				dvbTTransponder->fecRateHigh = FEC_AUTO;
				dvbTTransponder->fecRateLow = FEC_NONE;
				dvbTTransponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbTTransponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbTTransponder->hierarchy = HIERARCHY_NONE;
				transponders.append(currentTransponder);
			}
		}

		for (int frequency = 474000000; frequency <= 858000000; frequency += 8000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
			DvbTTransponder *dvbTTransponder =
				currentTransponder.as<DvbTTransponder>();
			dvbTTransponder->frequency = frequency;
			dvbTTransponder->bandwidthHz = 8000000;
			dvbTTransponder->modulation = QAM_AUTO;
			dvbTTransponder->fecRateHigh = FEC_AUTO;
			dvbTTransponder->fecRateLow = FEC_NONE;
			dvbTTransponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			dvbTTransponder->guardInterval = GUARD_INTERVAL_AUTO;
			dvbTTransponder->hierarchy = HIERARCHY_NONE;
			transponders.append(currentTransponder);
		}
	} else if ((autoScanSource == QLatin1String("AUTO-T-Taiwan"))||
		   (autoScanSource == QLatin1String("AUTO-T2-Taiwan"))) {
		for (int frequency = 527000000; frequency <= 599000000; frequency += 6000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::DvbT);
			DvbTTransponder *dvbTTransponder =
				currentTransponder.as<DvbTTransponder>();
			dvbTTransponder->frequency = frequency;
			dvbTTransponder->bandwidthHz = 6000000;
			dvbTTransponder->modulation = QAM_AUTO;
			dvbTTransponder->fecRateHigh = FEC_AUTO;
			dvbTTransponder->fecRateLow = FEC_NONE;
			dvbTTransponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			dvbTTransponder->guardInterval = GUARD_INTERVAL_AUTO;
			dvbTTransponder->hierarchy = HIERARCHY_NONE;
			transponders.append(currentTransponder);
		}
	}

	// Seek for DVB-T2 transponders

	if ((autoScanSource == QLatin1String("AUTO-T2-Normal")) ||
		   (autoScanSource == QLatin1String("AUTO-T2-Offsets"))) {
		bool offsets = (autoScanSource == QLatin1String("AUTO-T2-Offsets"));

		for (int frequency = 177500000; frequency <= 226500000; frequency += 7000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
			DvbT2Transponder *dvbT2Transponder = currentTransponder.as<DvbT2Transponder>();
			dvbT2Transponder->frequency = frequency;
			dvbT2Transponder->bandwidthHz = 7000000;
			dvbT2Transponder->modulation = QAM_AUTO;
			dvbT2Transponder->fecRateHigh = FEC_AUTO;
			dvbT2Transponder->fecRateLow = FEC_NONE;
			dvbT2Transponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			dvbT2Transponder->guardInterval = GUARD_INTERVAL_AUTO;
			dvbT2Transponder->hierarchy = HIERARCHY_NONE;
			dvbT2Transponder->streamId = 0;
			transponders.append(currentTransponder);
		}

		for (int frequency = 474000000; frequency <= 858000000; frequency += 8000000) {
			for (int i = 0; i < 3; ++i) {
				if ((i != 0) && (!offsets)) {
					break;
				}

				int offset = 0;

				if (i == 1) {
					offset = -167000;
				} else if (i == 2) {
					offset = 167000;
				}

				DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
				DvbT2Transponder *dvbT2Transponder = currentTransponder.as<DvbT2Transponder>();
				dvbT2Transponder->frequency = frequency + offset;
				dvbT2Transponder->bandwidthHz = 8000000;
				dvbT2Transponder->modulation = QAM_AUTO;
				dvbT2Transponder->fecRateHigh = FEC_AUTO;
				dvbT2Transponder->fecRateLow = FEC_NONE;
				dvbT2Transponder->transmissionMode = TRANSMISSION_MODE_AUTO;
				dvbT2Transponder->guardInterval = GUARD_INTERVAL_AUTO;
				dvbT2Transponder->hierarchy = HIERARCHY_NONE;
				dvbT2Transponder->streamId = 0;
				transponders.append(currentTransponder);
			}
		}
	} else if (autoScanSource == QLatin1String("AUTO-T2-Australia")) {
		for (int frequency = 177500000; frequency <= 226500000; frequency += 7000000) {
			for (int i = 0; i < 2; ++i) {
				int offset = 0;

				if (i == 1) {
					offset = 125000;
				}

				DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
				DvbT2Transponder *dvbT2Transponder =
					currentTransponder.as<DvbT2Transponder>();
				dvbT2Transponder->frequency = frequency + offset;
				dvbT2Transponder->bandwidthHz = 7000000;
				dvbT2Transponder->modulation = QAM_AUTO;
				dvbT2Transponder->fecRateHigh = FEC_AUTO;
				dvbT2Transponder->fecRateLow = FEC_NONE;
				dvbT2Transponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbT2Transponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbT2Transponder->hierarchy = HIERARCHY_NONE;
				dvbT2Transponder->streamId = 0;
				transponders.append(currentTransponder);
			}
		}

		for (int frequency = 529500000; frequency <= 816500000; frequency += 7000000) {
			for (int i = 0; i < 2; ++i) {
				int offset = 0;

				if (i == 1) {
					offset = 125000;
				}

				DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
				DvbT2Transponder *dvbT2Transponder =
					currentTransponder.as<DvbT2Transponder>();
				dvbT2Transponder->frequency = frequency + offset;
				dvbT2Transponder->bandwidthHz = 7000000;
				dvbT2Transponder->modulation = QAM_AUTO;
				dvbT2Transponder->fecRateHigh = FEC_AUTO;
				dvbT2Transponder->fecRateLow = FEC_NONE;
				dvbT2Transponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbT2Transponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbT2Transponder->hierarchy = HIERARCHY_NONE;
				dvbT2Transponder->streamId = 0;
				transponders.append(currentTransponder);
			}
		}
	} else if (autoScanSource == QLatin1String("AUTO-T2-Italy")) {
		static const int italyVhf[] = { 177500000, 186000000, 194500000, 203500000,
						212500000, 219500000, 226500000 };

		for (unsigned i = 0; i < (sizeof(italyVhf) / sizeof(italyVhf[0])); ++i) {
			for (int j = 0; j < 2; ++j) {
				DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
				DvbT2Transponder *dvbT2Transponder =
					currentTransponder.as<DvbT2Transponder>();
				dvbT2Transponder->frequency = italyVhf[i];
				dvbT2Transponder->bandwidthHz = ((j == 0) ?
					7000000 :
					8000000);
				dvbT2Transponder->modulation = QAM_AUTO;
				dvbT2Transponder->fecRateHigh = FEC_AUTO;
				dvbT2Transponder->fecRateLow = FEC_NONE;
				dvbT2Transponder->transmissionMode =
					TRANSMISSION_MODE_AUTO;
				dvbT2Transponder->guardInterval =
					GUARD_INTERVAL_AUTO;
				dvbT2Transponder->hierarchy = HIERARCHY_NONE;
				dvbT2Transponder->streamId = 0;
				transponders.append(currentTransponder);
			}
		}

		for (int frequency = 474000000; frequency <= 858000000; frequency += 8000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
			DvbT2Transponder *dvbT2Transponder =
				currentTransponder.as<DvbT2Transponder>();
			dvbT2Transponder->frequency = frequency;
			dvbT2Transponder->bandwidthHz = 8000000;
			dvbT2Transponder->modulation = QAM_AUTO;
			dvbT2Transponder->fecRateHigh = FEC_AUTO;
			dvbT2Transponder->fecRateLow = FEC_NONE;
			dvbT2Transponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			dvbT2Transponder->guardInterval = GUARD_INTERVAL_AUTO;
			dvbT2Transponder->hierarchy = HIERARCHY_NONE;
			dvbT2Transponder->streamId = 0;
			transponders.append(currentTransponder);
		}
	} else if (autoScanSource == QLatin1String("AUTO-T2-Taiwan")) {
		for (int frequency = 527000000; frequency <= 599000000; frequency += 6000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::DvbT2);
			DvbT2Transponder *dvbT2Transponder =
				currentTransponder.as<DvbT2Transponder>();
			dvbT2Transponder->frequency = frequency;
			dvbT2Transponder->bandwidthHz = 6000000;
			dvbT2Transponder->modulation = QAM_AUTO;
			dvbT2Transponder->fecRateHigh = FEC_AUTO;
			dvbT2Transponder->fecRateLow = FEC_NONE;
			dvbT2Transponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			dvbT2Transponder->guardInterval = GUARD_INTERVAL_AUTO;
			dvbT2Transponder->hierarchy = HIERARCHY_NONE;
			dvbT2Transponder->streamId = 0;
			transponders.append(currentTransponder);
		}
	}

	// Seek for ISDB-T transponders

	if (autoScanSource == QLatin1String("AUTO-UHF-6MHz")) {
		for (int frequency = 473142857; frequency <= 803142857; frequency += 6000000) {
			DvbTransponder currentTransponder(DvbTransponderBase::IsdbT);
			IsdbTTransponder *isdbTTransponder =
				currentTransponder.as<IsdbTTransponder>();
			isdbTTransponder->frequency = frequency;
			isdbTTransponder->bandwidthHz = 6000000;
			isdbTTransponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			isdbTTransponder->guardInterval = GUARD_INTERVAL_AUTO;
			isdbTTransponder->partialReception = AUTO_PARTIAL_RECEPTION;
			isdbTTransponder->soundBroadcasting = 0;
			for (int i = 0; i < 3; i++) {
				isdbTTransponder->layerEnabled[i] = true;
				isdbTTransponder->modulation[i] = QAM_AUTO;
				isdbTTransponder->fecRate[i] = FEC_AUTO;
				isdbTTransponder->interleaving[i] = AUTO_INTERLEAVE;
				isdbTTransponder->segmentCount[i] = 15;
			}
			transponders.append(currentTransponder);
		}
	}
}

static DvbLinuxDevice *linuxBackend(DvbDevice *device)
{
	return dynamic_cast<DvbLinuxDevice *>(const_cast<DvbBackendDevice *>(device->getBackendDevice()));
}

DvbScan::~DvbScan()
{
	if (tableThread) {
		DvbLinuxDevice *linuxDevice = linuxBackend(device);

		if (linuxDevice && linuxDevice->dvbv5_parms) {
			linuxDevice->dvbv5_parms->abort = 1;
		}

		tableThread->quit();
		tableThread->wait();
	}
}

void DvbScan::start()
{
	connect(device, SIGNAL(stateChanged()), this, SLOT(deviceStateChanged()));
	updateState();
}

void DvbScan::deviceStateChanged()
{
	if (device->getDeviceState() == DvbDevice::DeviceReleased) {
		qCWarning(logDvb, "Device was released. Stopping scan");
		emit scanFinished();
		return;
	}

	if (state == ScanTuning) {
		updateState();
	}
}

static void processNitDescriptor(const DvbDescriptor &descriptor, DvbBackendDevice *device,
				 DvbTransponderBase::TransmissionType transponderType,
				 QList<DvbTransponder> &transponders);

QString DvbScan::snrText() const
{
	switch (scale) {
	case DvbBackendDevice::dBuV:
	case DvbBackendDevice::NotSupported:
		return QString();
	case DvbBackendDevice::Percentage:
		return QString::number(snr, 'f', 0) + '%';
	case DvbBackendDevice::Decibel:
		return QString::number(snr, 'f', 2) + " dB";
	};

	return QString();
}

static uint32_t scanDeliverySystem(const DvbTransponder &transponder)
{
	switch (transponder.getTransmissionType()) {
	case DvbTransponderBase::DvbC:
		return SYS_DVBC_ANNEX_A;
	case DvbTransponderBase::DvbS:
		return SYS_DVBS;
	case DvbTransponderBase::DvbS2:
		return SYS_DVBS2;
	case DvbTransponderBase::DvbT:
		return SYS_DVBT;
	case DvbTransponderBase::DvbT2:
		return SYS_DVBT2;
	case DvbTransponderBase::IsdbT:
		return SYS_ISDBT;
	case DvbTransponderBase::Atsc:
		return SYS_ATSC;
	default:
		return SYS_UNDEFINED;
	};
}

static void readNitTransponders(struct dvb_table_nit *nit,
				 DvbTransponderBase::TransmissionType transponderType,
				 DvbBackendDevice *device, QList<DvbTransponder> &transponders)
{
	if (!nit) {
		return;
	}

	for (struct dvb_table_nit_transport *transport = nit->transport;
	     transport; transport = transport->next) {
		for (struct dvb_desc *desc = transport->descriptor;
		     desc; desc = desc->next) {
			DvbDescriptor wrapper((const char *)desc, desc->length + 2);

			processNitDescriptor(wrapper, device, transponderType, transponders);
		}
	}
}

DvbScanTableReader::DvbScanTableReader(DvbLinuxDevice *device_, const QString &source_,
	const DvbTransponder &transponder_, bool useOtherNit_) :
	transponder(transponder_), timeoutMultiply(1), device(device_), source(source_), useOtherNit(useOtherNit_)
{
}

void DvbScanTableReader::readTables()
{
	QList<DvbPreviewChannel> channels;

	nitTransponders.clear();

	int dmxFd = open(QFile::encodeName(device->demuxPath).constData(),
			 O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (dmxFd < 0) {
		qCWarning(logDvb, "Cannot open demux %s for scan", qPrintable(device->demuxPath));
		emit tablesRead(channels);
		return;
	}

	struct dvb_file *entries = NULL;

	struct dvb_v5_descriptors *tables = dvb_get_ts_tables(device->dvbv5_parms, dmxFd,
							    scanDeliverySystem(transponder), 0, timeoutMultiply);

	/*
	 * On abort, libdvbv5 returns a partially-filled table whose last
	 * PMT entry (or the PAT itself) is NULL; passing it to
	 * dvb_store_channel() would dereference NULL.
	 * Treat any abort as "no tables read".
	 */
	if (tables && !device->dvbv5_parms->abort) {
		dvb_store_channel(&entries, device->dvbv5_parms, tables, 0, 0);

		for (struct dvb_entry *entry = entries ? entries->first_entry : NULL;
		     entry; entry = entry->next) {
			DvbPreviewChannel channel;

			channel.source = source;
			channel.transponder = transponder;
			channel.vchannel = entry->vchannel ?
				QString::fromUtf8(entry->vchannel) : QString();
			channel.name = entry->channel ?
				QString::fromUtf8(entry->channel) : QString();
			channel.networkId = entry->network_id;
			channel.transportStreamId = entry->transport_id;
			channel.serviceId = entry->service_id;
			channel.hasVideo = entry->video_pid_len > 0;
			channel.audioPid = entry->audio_pid_len ? entry->audio_pid[0] : -1;
			channel.pmtPid = 0;

			for (unsigned i = 0; i < tables->num_program; ++i) {
				if (tables->program[i].pat_pgm->service_id == entry->service_id) {
					channel.pmtPid = tables->program[i].pat_pgm->pid;
					break;
				}
			}

			for (struct dvb_table_sdt_service *service =
			     tables->sdt ? tables->sdt->service : NULL;
			     service; service = service->next) {
				if (service->service_id != entry->service_id) {
					continue;
				}

				channel.isScrambled = service->free_CA_mode != 0;

				for (struct dvb_desc *desc = service->descriptor;
				     desc; desc = desc->next) {
					if (desc->type != service_descriptor) {
						continue;
					}

					struct dvb_desc_service *serviceDesc = (struct dvb_desc_service *)desc;

					if (serviceDesc->provider) {
						channel.provider =
							QString::fromUtf8(serviceDesc->provider);
					}
				}

				break;
			}

			if (channel.name.isEmpty()) {
				channel.name = QString(QLatin1String("#0 %1:%2")).
					       arg(channel.transportStreamId).
					       arg(channel.serviceId);
			}

			channel.snr = snrText;

			channels.append(channel);

			qCDebug(logDvb, "Found channel %s", qPrintable(channel.name));
		}

		if (readNit && useOtherNit && !device->dvbv5_parms->abort) {
			struct dvb_table_nit *otherNit = NULL;

			if (dvb_read_section(device->dvbv5_parms, dmxFd, DVB_TABLE_NIT2,
						 DVB_TABLE_NIT_PID, (void **)&otherNit, 10 * timeoutMultiply) == 0) {
				readNitTransponders(otherNit, transponder.getTransmissionType(),
						     device, nitTransponders);
				dvb_table_nit_free(otherNit);
			}
		}

		dvb_file_free(entries);
		dvb_scan_free_handler_table(tables);
	} else {
		if (device->dvbv5_parms->abort)
			qCInfo(logDvb, "Scan aborted");
		else
			qCWarning(logDvb, "Cannot read TS tables");

		/* tables is NULL or partially filled; freeing is safe. */
		dvb_scan_free_handler_table(tables);
	}

	close(dmxFd);

	emit tablesRead(channels);
}

void DvbScan::startTableRead()
{
	DvbLinuxDevice *linuxDevice = linuxBackend(device);

	if (!linuxDevice) {
		qCWarning(logDvb, "Scan requires the Linux DVB device");
		emit scanFinished();
		return;
	}

	/*
	 * Frontend stats are only valid while channel is tuned.
	 * Read them once before starting the table read.
	 */
	snr = device->getSnr(scale);

	if (!tableThread) {
		tableThread = new QThread(this);
		tableReader = new DvbScanTableReader(linuxDevice, source, transponder, useOtherNit);
		tableReader->moveToThread(tableThread);
		connect(tableThread, &QThread::finished, tableReader, &QObject::deleteLater);
		connect(tableReader, &DvbScanTableReader::tablesRead,
			this, &DvbScan::onTablesRead);
		tableThread->start();
	}

	tableReader->transponder = transponder;
	tableReader->snrText = snrText();
	tableReader->readNit = (!isAuto &&
			       transponder.getTransmissionType() != DvbTransponderBase::Atsc);

	/* The user-tunable scan timeout (ms) scales the per-table read
	 * timeouts that libdvbv5 applies internally (seconds). */
	tableReader->timeoutMultiply = qMax(1u, (unsigned)device->tuningTimeout() / 1000u);

	QMetaObject::invokeMethod(tableReader, "readTables", Qt::QueuedConnection);
}

void DvbScan::onTablesRead(const QList<DvbPreviewChannel> &channels)
{
	if (!tableReader->nitTransponders.isEmpty()) {
		transponders.append(tableReader->nitTransponders);
		tableReader->nitTransponders.clear();
	}

	if (!channels.isEmpty()) {
		emit foundChannels(channels);
	}

	if (isLive) {
		qCInfo(logDvb, "Scanning while live stream. Can't change the transponder");
		emit scanFinished();
		return;
	}

	state = ScanTune;
	updateState();
}

void DvbScan::updateState()
{
	while (true) {
		switch (state) {
		case ScanTables:
			return;

		case ScanTuning: {
			switch (device->getDeviceState()) {
			case DvbDevice::DeviceIdle:
				state = ScanTune;
				break;

			case DvbDevice::DeviceTuned:
				if (isAuto) {
					transponders[transponderIndex - 1] =
						device->getAutoTransponder();
				}

				state = ScanTables;
				startTableRead();
				break;

			default:
				return;
			}

			break;
		    }

		case ScanTune: {
			if (isLive) {
				state = ScanTables;
				startTableRead();
				return;
		    }

			if (transponders.size() > 0) {
				emit scanProgress((100 * transponderIndex) / transponders.size());
			}

			if (transponderIndex >= transponders.size()) {
				emit scanFinished();
				return;
			}

			transponder = transponders.at(transponderIndex);
			++transponderIndex;

			state = ScanTuning;

			if (!isAuto) {
				device->tune(transponder);
			} else {
				device->autoTune(transponder);
			}

			return;
		    }
		}
	}
}

static uint32_t extractDvbCModulation(const DvbCableDescriptor &descriptor)
{
	switch (descriptor.modulation()) {
	case 1:
		return QAM_16;
	case 2:
		return QAM_32;
	case 3:
		return QAM_64;
	case 4:
		return QAM_128;
	case 5:
		return QAM_256;
	default:
		return QAM_AUTO;
	}
}

static uint32_t extractDvbCFecRate(const DvbCableDescriptor &descriptor)
{
	switch (descriptor.fecRate()) {
	case 1:
		return FEC_1_2;
	case 2:
		return FEC_2_3;
	case 3:
		return FEC_3_4;
	case 4:
		return FEC_5_6;
	case 5:
		return FEC_7_8;
	case 6:
		return FEC_8_9;
	case 7:
		return FEC_3_5;
	case 8:
		return FEC_4_5;
	case 9:
		return FEC_9_10;
	case 15:
		return FEC_NONE;
	default:
		return FEC_AUTO;
	}
}

static uint32_t extractDvbSPolarization(const DvbSatelliteDescriptor &descriptor)
{
	switch (descriptor.polarization()) {
	case 0:
		return POLARIZATION_H;
	case 1:
		return POLARIZATION_V;
	case 2:
		return POLARIZATION_L;
	default:
		return POLARIZATION_R;
	}
}

static uint32_t extractDvbSFecRate(const DvbSatelliteDescriptor &descriptor)
{
	switch (descriptor.fecRate()) {
	case 1:
		return FEC_1_2;
	case 2:
		return FEC_2_3;
	case 3:
		return FEC_3_4;
	case 4:
		return FEC_5_6;
	case 5:
		return FEC_7_8;
	case 6:
		return FEC_8_9;
	case 7:
		return FEC_3_5;
	case 8:
		return FEC_4_5;
	case 9:
		return FEC_9_10;
	default:
		return FEC_AUTO;
	}
}

static uint32_t extractDvbS2Modulation(
	const DvbSatelliteDescriptor &descriptor)
{
	switch (descriptor.modulation()) {
	case 1:
		return QPSK;
	case 2:
		return PSK_8;
	default:
		return QAM_AUTO;
	}
}

static uint32_t extractDvbS2RollOff(const DvbSatelliteDescriptor &descriptor)
{
	switch (descriptor.rollOff()) {
	case 0:
		return ROLLOFF_35;
	case 1:
		return ROLLOFF_25;
	case 2:
		return ROLLOFF_20;
	default:
		return ROLLOFF_AUTO;
	}
}

static uint32_t extractDvbTBandwidth(const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.bandwidth()) {
	case 0:
		return 8000000;
	case 1:
		return 7000000;
	case 2:
		return 6000000;
	case 3:
		return 5000000;
	default:
		return 0;
	}
}

static uint32_t extractDvbTModulation(
	const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.constellation()) {
	case 0:
		return QPSK;
	case 1:
		return QAM_16;
	case 2:
		return QAM_64;
	default:
		return QAM_AUTO;
	}
}

static uint32_t extractDvbTFecRateHigh(const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.fecRateHigh()) {
	case 0:
		return FEC_1_2;
	case 1:
		return FEC_2_3;
	case 2:
		return FEC_3_4;
	case 3:
		return FEC_5_6;
	case 4:
		return FEC_7_8;
	default:
		return FEC_AUTO;
	}
}

static uint32_t extractDvbTFecRateLow(const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.fecRateLow()) {
	case 0:
		return FEC_1_2;
	case 1:
		return FEC_2_3;
	case 2:
		return FEC_3_4;
	case 3:
		return FEC_5_6;
	case 4:
		return FEC_7_8;
	default:
		return FEC_AUTO;
	}
}

static uint32_t extractDvbTTransmissionMode(const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.transmissionMode()) {
	case 0:
		return TRANSMISSION_MODE_2K;
	case 1:
		return TRANSMISSION_MODE_8K;
	case 2:
		return TRANSMISSION_MODE_4K;
	default:
		return TRANSMISSION_MODE_AUTO;
	}
}

static uint32_t extractDvbTGuardInterval(const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.guardInterval()) {
	case 0:
		return GUARD_INTERVAL_1_32;
	case 1:
		return GUARD_INTERVAL_1_16;
	case 2:
		return GUARD_INTERVAL_1_8;
	default:
		return GUARD_INTERVAL_1_4;
	}
}

static uint32_t extractDvbTHierarchy(const DvbTerrestrialDescriptor &descriptor)
{
	switch (descriptor.hierarchy() & 0x3) {
	case 0:
		return HIERARCHY_NONE;
	case 1:
		return HIERARCHY_1;
	case 2:
		return HIERARCHY_2;
	default:
		return HIERARCHY_4;
	}
}

// FIXME: Implement DvbT2Descriptor

static void processNitDescriptor(const DvbDescriptor &descriptor, DvbBackendDevice *device,
				 DvbTransponderBase::TransmissionType transponderType,
				 QList<DvbTransponder> &transponders)
{
	DvbTransponder newTransponder(transponderType);

	switch (transponderType) {
	case DvbTransponderBase::Invalid:
		qCWarning(logDvb, "Invalid transponder type");
		return;
	case DvbTransponderBase::DvbC: {
		if (descriptor.descriptorTag() != 0x44) {
			return;
		}

		DvbCableDescriptor cableDescriptor(descriptor);

		if (!cableDescriptor.isValid()) {
			return;
		}

		newTransponder = DvbTransponder(DvbTransponderBase::DvbC);
		DvbCTransponder *dvbCTransponder = newTransponder.as<DvbCTransponder>();
		dvbCTransponder->frequency =
			DvbDescriptor::bcdToInt(cableDescriptor.frequency(), 100);
		dvbCTransponder->symbolRate =
			DvbDescriptor::bcdToInt(cableDescriptor.symbolRate(), 100);
		dvbCTransponder->modulation = extractDvbCModulation(cableDescriptor);
		dvbCTransponder->fecRate = extractDvbCFecRate(cableDescriptor);

		qCDebug(logDvb, "Added transponder: %.2f MHz", dvbCTransponder->frequency / 1000000.);
		break;
	    }
	case DvbTransponderBase::DvbS:
	case DvbTransponderBase::DvbS2: {
		if (descriptor.descriptorTag() != 0x43) {
			return;
		}

		DvbSatelliteDescriptor satelliteDescriptor(descriptor);

		if (!satelliteDescriptor.isValid()) {
			return;
		}

		DvbSTransponder *dvbSTransponder;

		if (!satelliteDescriptor.isDvbS2()) {
			newTransponder = DvbTransponder(DvbTransponderBase::DvbS);
			dvbSTransponder = newTransponder.as<DvbSTransponder>();
		} else {
			if ((device->getTransmissionTypes() & DvbDevice::DvbS2) == 0) {
				return;
			}

			newTransponder = DvbTransponder(DvbTransponderBase::DvbS2);
			DvbS2Transponder *dvbS2Transponder = newTransponder.as<DvbS2Transponder>();
			dvbS2Transponder->modulation = extractDvbS2Modulation(satelliteDescriptor);
			dvbS2Transponder->rollOff = extractDvbS2RollOff(satelliteDescriptor);
			dvbSTransponder = dvbS2Transponder;
		}

		dvbSTransponder->frequency =
			DvbDescriptor::bcdToInt(satelliteDescriptor.frequency(), 10);
		dvbSTransponder->polarization = extractDvbSPolarization(satelliteDescriptor);
		dvbSTransponder->symbolRate =
			DvbDescriptor::bcdToInt(satelliteDescriptor.symbolRate(), 100);
		dvbSTransponder->fecRate = extractDvbSFecRate(satelliteDescriptor);

		qCDebug(logDvb, "Added transponder: %.2f MHz", dvbSTransponder->frequency / 1000000.);
		break;
	    }
	case DvbTransponderBase::DvbT2:
		// FIXME: Implement T2_delivery_system_descriptor
		// descriptor 0x7f, extension descriptor 0x04  or use libdvbv5

	case DvbTransponderBase::DvbT: {
		if (descriptor.descriptorTag() != 0x5a) {
			return;
		}

		DvbTerrestrialDescriptor terrestrialDescriptor(descriptor);

		if (!terrestrialDescriptor.isValid()) {
			return;
		}

		newTransponder = DvbTransponder(DvbTransponderBase::DvbT);
		DvbTTransponder *dvbTTransponder = newTransponder.as<DvbTTransponder>();
		dvbTTransponder->frequency = terrestrialDescriptor.frequency() * 10;
		dvbTTransponder->bandwidthHz = extractDvbTBandwidth(terrestrialDescriptor);
		dvbTTransponder->modulation = extractDvbTModulation(terrestrialDescriptor);
		dvbTTransponder->fecRateHigh = extractDvbTFecRateHigh(terrestrialDescriptor);
		dvbTTransponder->fecRateLow = extractDvbTFecRateLow(terrestrialDescriptor);
		dvbTTransponder->transmissionMode =
			extractDvbTTransmissionMode(terrestrialDescriptor);
		dvbTTransponder->guardInterval = extractDvbTGuardInterval(terrestrialDescriptor);
		dvbTTransponder->hierarchy = extractDvbTHierarchy(terrestrialDescriptor);

		if (dvbTTransponder->hierarchy == HIERARCHY_NONE) {
			dvbTTransponder->fecRateLow = FEC_NONE;
		}

		qCDebug(logDvb, "Added transponder: %.2f MHz", dvbTTransponder->frequency / 1000000.);
		break;
	    }
	case DvbTransponderBase::Atsc:
		return;
	case DvbTransponderBase::IsdbT:
		if (descriptor.descriptorTag() != 0xfa) {
			return;
		}

		IsdbTerrestrialDescriptor IsdbTDescriptor(descriptor);

		if (!IsdbTDescriptor.isValid()) {
			return;
		}

		for (int i = 0; i < IsdbTDescriptor.frequencyLength(); i++) {
			newTransponder = DvbTransponder(DvbTransponderBase::IsdbT);
			IsdbTTransponder *isdbTTransponder = newTransponder.as<IsdbTTransponder>();

			isdbTTransponder->frequency =
				(uint32_t)((((uint64_t)IsdbTDescriptor.frequency(i)) * 1000000ul) / 7);
			isdbTTransponder->bandwidthHz = 6000000;
			isdbTTransponder->transmissionMode = TRANSMISSION_MODE_AUTO;
			isdbTTransponder->guardInterval = GUARD_INTERVAL_AUTO;
			isdbTTransponder->partialReception = AUTO_PARTIAL_RECEPTION;
			isdbTTransponder->soundBroadcasting = 0;
			for (int i = 0; i < 3; i++) {
				isdbTTransponder->layerEnabled[i] = true;
				isdbTTransponder->modulation[i] = QAM_AUTO;
				isdbTTransponder->fecRate[i] = FEC_AUTO;
				isdbTTransponder->interleaving[i] = AUTO_INTERLEAVE;
				isdbTTransponder->segmentCount[i] = 15;
			}

			bool duplicate = false;

			foreach (const DvbTransponder &existingTransponder, transponders) {
				if (existingTransponder.corresponds(newTransponder)) {
					duplicate = true;
					break;
				}
			}
			if (duplicate)
				continue;

			transponders.append(newTransponder);
			qCDebug(logDvb, "Added transponder: %.2f MHz", isdbTTransponder->frequency / 1000000.);
		}
		return;
	}


	// New transponder was found. Add it
	foreach (const DvbTransponder &existingTransponder, transponders) {
		if (existingTransponder.corresponds(newTransponder))
			return;
	}

	transponders.append(newTransponder);
}

#include "moc_dvbscan.cpp"
