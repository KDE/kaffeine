/*
 * dvbchanneldialog.cpp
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

#include <KConfigGroup>
#include <KMessageBox>
#include <QAction>
#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QSpinBox>

#include <frontend.h>
#include <libdvbv5/dvb-fe.h>

#include "dvbchanneldialog.h"
#include "dvbchanneldialog_p.h"
#include "dvbsi.h"
#include "../iso-codes.h"

bool DvbChannelLessThan::operator()(const DvbSharedChannel &x, const DvbSharedChannel &y) const
{
	switch (sortOrder) {
	case ChannelNameAscending:
		if (x->name != y->name) {
			return (x->name.localeAwareCompare(y->name) < 0);
		}

		break;
	case ChannelNameDescending:
		if (x->name != y->name) {
			return (x->name.localeAwareCompare(y->name) > 0);
		}

		break;
	case ChannelNumberAscending:
		if (x->number != y->number) {
			return (x->number < y->number);
		}

		break;
	case ChannelNumberDescending:
		if (x->number != y->number) {
			return (x->number > y->number);
		}

		break;
	}

	return (x < y);
}

DvbChannelTableModel::DvbChannelTableModel(QObject *parent) :
	TableModel<DvbChannelTableModelHelper>(parent), channelModel(NULL),
	dndInsertBeforeNumber(-1), dndEventPosted(false)
{
}

DvbChannelTableModel::~DvbChannelTableModel()
{
}

void DvbChannelTableModel::setChannelModel(DvbChannelModel *channelModel_)
{
	if (channelModel != NULL) {
		qCWarning(logDvb, "Channel model already set");
		return;
	}

	channelModel = channelModel_;
	connect(channelModel, SIGNAL(channelAdded(DvbSharedChannel)),
		this, SLOT(channelAdded(DvbSharedChannel)));
	connect(channelModel, SIGNAL(channelAboutToBeUpdated(DvbSharedChannel)),
		this, SLOT(channelAboutToBeUpdated(DvbSharedChannel)));
	connect(channelModel, SIGNAL(channelUpdated(DvbSharedChannel)),
		this, SLOT(channelUpdated(DvbSharedChannel)));
	connect(channelModel, SIGNAL(channelRemoved(DvbSharedChannel)),
		this, SLOT(channelRemoved(DvbSharedChannel)));
	reset(channelModel->getChannels());
}

QVariant DvbChannelTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
	if ((orientation == Qt::Horizontal) && (role == Qt::DisplayRole)) {
		switch (section) {
		case 0:
			return i18nc("@title:column tv show", "Channel");
		case 1:
			return i18nc("@title:column tv channel", "Number");
		}
	}

	return QVariant();
}

QVariant DvbChannelTableModel::data(const QModelIndex &index, int role) const
{
	const DvbSharedChannel &channel = value(index);

	if (channel.isValid()) {
		switch (role) {
		case Qt::DecorationRole:
			if (index.column() == 0) {
				if (channel->hasVideo) {
					if (!channel->isScrambled) {
						return QIcon::fromTheme(QLatin1String("video-television"), QIcon(":video-television"));
					} else {
						return QIcon::fromTheme(QLatin1String("video-television-encrypted"), QIcon(":video-television-encrypted"));
					}
				} else {
					if (!channel->isScrambled) {
						return QIcon::fromTheme(QLatin1String("text-speak"), QIcon(":text-speak"));
					} else {
						return QIcon::fromTheme(QLatin1String("audio-radio-encrypted"), QIcon(":audio-radio-encrypted"));
					}
				}
			}

			break;
		case Qt::DisplayRole:
			switch (index.column()) {
			case 0:
				return channel->name;
			case 1:
				return channel->number;
			}

			break;
		}
	}

	return QVariant();
}

void DvbChannelTableModel::sort(int column, Qt::SortOrder order)
{
	DvbChannelLessThan::SortOrder sortOrder;

	if (order == Qt::AscendingOrder) {
		if (column == 0) {
			sortOrder = DvbChannelLessThan::ChannelNameAscending;
		} else {
			sortOrder = DvbChannelLessThan::ChannelNumberAscending;
		}
	} else {
		if (column == 0) {
			sortOrder = DvbChannelLessThan::ChannelNameDescending;
		} else {
			sortOrder = DvbChannelLessThan::ChannelNumberDescending;
		}
	}

	internalSort(sortOrder);
}

Qt::ItemFlags DvbChannelTableModel::flags(const QModelIndex &index) const
{
	if (index.isValid()) {
		return (QAbstractTableModel::flags(index) | Qt::ItemIsDragEnabled);
	} else {
		return (QAbstractTableModel::flags(index) | Qt::ItemIsDropEnabled);
	}
}

QMimeData *DvbChannelTableModel::mimeData(const QModelIndexList &indexes) const
{
	QList<DvbSharedChannel> selectedChannels;

	foreach (const QModelIndex &index, indexes) {
		if (index.column() == 0) {
			selectedChannels.append(value(index));
		}
	}

	QMimeData *mimeData = new QMimeData();
	mimeData->setData(QLatin1String("application/x-org.kde.kaffeine-selectedchannels"), QByteArray());
	// this way the list will be properly deleted once drag and drop ends
	mimeData->setProperty("SelectedChannels", QVariant::fromValue(selectedChannels));
	return mimeData;
}

QStringList DvbChannelTableModel::mimeTypes() const
{
	return QStringList(QLatin1String("application/x-org.kde.kaffeine-selectedchannels"));
}

Qt::DropActions DvbChannelTableModel::supportedDropActions() const
{
	return Qt::MoveAction;
}

bool DvbChannelTableModel::dropMimeData(const QMimeData *data, Qt::DropAction action, int row,
	int column, const QModelIndex &parent)
{
	Q_UNUSED(column)
	Q_UNUSED(parent)
	dndSelectedChannels.clear();
	dndInsertBeforeNumber = -1;

	if (action == Qt::MoveAction) {
		dndSelectedChannels =
			data->property("SelectedChannels").value<QList<DvbSharedChannel> >();
		const DvbSharedChannel &dndInsertBeforeChannel = value(row);

		if (dndInsertBeforeChannel.isValid()) {
			dndInsertBeforeNumber = dndInsertBeforeChannel->number;
		}

		if (!dndSelectedChannels.isEmpty() && !dndEventPosted) {
			dndEventPosted = true;
			QCoreApplication::postEvent(this, new QEvent(QEvent::User));
		}
	}

	return false;
}

void DvbChannelTableModel::setFilter(const QString &filter)
{
	// Qt::CaseSensitive == no filtering
	helper.filter.setCaseSensitivity(
		filter.isEmpty() ? Qt::CaseSensitive : Qt::CaseInsensitive);
	helper.filter.setPattern(filter);
	reset(channelModel->getChannels());
}

void DvbChannelTableModel::channelAdded(const DvbSharedChannel &channel)
{
	insert(channel);
}

void DvbChannelTableModel::channelAboutToBeUpdated(const DvbSharedChannel &channel)
{
	aboutToUpdate(channel);
}

void DvbChannelTableModel::channelUpdated(const DvbSharedChannel &channel)
{
	update(channel);
}

void DvbChannelTableModel::channelRemoved(const DvbSharedChannel &channel)
{
	remove(channel);
}

void DvbChannelTableModel::customEvent(QEvent *event)
{
	Q_UNUSED(event)
	bool ok = true;
	emit checkChannelDragAndDrop(&ok);

	if (ok && !dndSelectedChannels.isEmpty()) {
		channelModel->dndMoveChannels(dndSelectedChannels, dndInsertBeforeNumber);
	}

	dndSelectedChannels.clear();
	dndEventPosted = false;
}

DvbChannelView::DvbChannelView(QWidget *parent) : QTreeView(parent), tableModel(NULL)
{
}

DvbChannelView::~DvbChannelView()
{
}

QAction *DvbChannelView::addEditAction()
{
	QAction *action = new QAction(QIcon::fromTheme(QLatin1String("configure"), QIcon(":configure")), i18nc("@action", "Edit"), this);
	connect(action, SIGNAL(triggered()), this, SLOT(editChannel()));
	addAction(action);
	return action;
}

QAction *DvbChannelView::addRemoveAction()
{
	QAction *action = new QAction(QIcon::fromTheme(QLatin1String("edit-delete"), QIcon(":edit-delete")), i18nc("@action", "Remove"), this);
	connect(action, SIGNAL(triggered()), this, SLOT(removeChannel()));
	addAction(action);
	return action;
}

void DvbChannelView::setModel(DvbChannelTableModel *tableModel_)
{
	tableModel = tableModel_;
	QTreeView::setModel(tableModel);
}

void DvbChannelView::checkChannelDragAndDrop(bool *ok)
{
	if ((*ok) && ((header()->sortIndicatorSection() != 1) ||
	    (header()->sortIndicatorOrder() != Qt::AscendingOrder))) {
		if (KMessageBox::warningContinueCancel(this, i18nc("@info",
			"The channels will be sorted by number to allow drag and drop.\n"
			"Do you want to continue?")) == KMessageBox::Continue) {
			sortByColumn(1, Qt::AscendingOrder);
		} else {
			*ok = false;
		}
	}
}

void DvbChannelView::channelPidsChanged(const DvbSharedChannel &channel)
{
	emit channelPidsUpdated(channel);
}

void DvbChannelView::editChannel()
{
	QModelIndex index = currentIndex();

	if (index.isValid()) {
		QDialog *dialog = new DvbChannelEditor(tableModel, tableModel->value(index), this);
		dialog->setAttribute(Qt::WA_DeleteOnClose, true);
		dialog->setModal(true);
		connect(dialog, SIGNAL(channelPidsChanged(DvbSharedChannel)),
			this, SLOT(channelPidsChanged(DvbSharedChannel)));
		dialog->show();
	}
}

void DvbChannelView::removeChannel()
{
	QList<DvbSharedChannel> selectedChannels;

	foreach (const QModelIndex &index, selectionModel()->selectedIndexes()) {
		if (index.column() == 0) {
			selectedChannels.append(tableModel->value(index));
		}
	}

	DvbChannelModel *channelModel = tableModel->getChannelModel();

	foreach (const DvbSharedChannel &channel, selectedChannels) {
		channelModel->removeChannel(channel);
	}
}

void DvbChannelView::removeAllChannels()
{
	DvbChannelModel *channelModel = tableModel->getChannelModel();

	foreach (const DvbSharedChannel &channel, channelModel->getChannels().values()) {
		channelModel->removeChannel(channel);
	}
}

static QLatin1String enumToStringFecRate(uint32_t fecRate)
{
	if ((fecRate < (sizeof(fe_code_rate_name) / sizeof(*fe_code_rate_name))) &&
	    (fe_code_rate_name[fecRate] != NULL)) {
		return QLatin1String(fe_code_rate_name[fecRate]);
	}

	return QLatin1String("");
}

static QString enumToStringModulation(uint32_t modulation)
{
	const char *text = "";

	switch (modulation) {
	case QAM_16: text = "16-QAM"; break;
	case QAM_32: text = "32-QAM"; break;
	case QAM_64: text = "64-QAM"; break;
	case QAM_128: text = "128-QAM"; break;
	case QAM_256: text = "256-QAM"; break;
	case QPSK: text = "QPSK"; break;
	case PSK_8: text = "8-PSK"; break;
	case APSK_16: text = "16-APSK"; break;
	case APSK_32: text = "32-APSK"; break;
	case DQPSK: text = "DQPSK"; break;
	case VSB_8: text = "8-VSB"; break;
	case VSB_16: text = "16-VSB"; break;
	case QAM_AUTO: text = "AUTO"; break;
	default:
		if ((modulation < (sizeof(fe_modulation_name) / sizeof(*fe_modulation_name))) &&
		    (fe_modulation_name[modulation] != NULL)) {
			text = fe_modulation_name[modulation];
		} else {
			return QString::number(modulation);
		}
		break;
	}

	return QLatin1String(text);
}

static QString enumToStringPolarization(uint32_t polarization)
{
	switch (polarization) {
	case POLARIZATION_H: return i18n("Horizontal");
	case POLARIZATION_V: return i18n("Vertical");
	case POLARIZATION_L: return i18n("Circular left");
	case POLARIZATION_R: return i18n("Circular right");
	case POLARIZATION_OFF: return i18n("Off");
	}

	return QString();
}

static QLatin1String enumToStringRollOff(uint32_t rollOff)
{
	const char *text = "";

	switch (rollOff) {
	case ROLLOFF_5: text = "0.05"; break;
	case ROLLOFF_10: text = "0.10"; break;
	case ROLLOFF_15: text = "0.15"; break;
	case ROLLOFF_20: text = "0.20"; break;
	case ROLLOFF_25: text = "0.25"; break;
	case ROLLOFF_35: text = "0.35"; break;
	case ROLLOFF_AUTO: text = "AUTO"; break;
	}

	return QLatin1String(text);
}

static QLatin1String enumToStringTransmissionMode(uint32_t transmissionMode)
{
	const char *text = "";

	switch (transmissionMode) {
	case TRANSMISSION_MODE_1K: text = "1k"; break;
	case TRANSMISSION_MODE_2K: text = "2k"; break;
	case TRANSMISSION_MODE_4K: text = "4k"; break;
	case TRANSMISSION_MODE_8K: text = "8k"; break;
	case TRANSMISSION_MODE_16K: text = "16k"; break;
	case TRANSMISSION_MODE_32K: text = "32k"; break;
	case TRANSMISSION_MODE_AUTO: text = "AUTO"; break;
	}

	return QLatin1String(text);
}

static QLatin1String enumToStringGuardInterval(uint32_t guardInterval)
{
	if ((guardInterval < (sizeof(fe_guard_interval_name) / sizeof(*fe_guard_interval_name))) &&
	    (fe_guard_interval_name[guardInterval] != NULL)) {
		return QLatin1String(fe_guard_interval_name[guardInterval]);
	}

	return QLatin1String("");
}

static QLatin1String enumToStringHierarchy(uint32_t hierarchy)
{
	if ((hierarchy < (sizeof(fe_hierarchy_name) / sizeof(*fe_hierarchy_name))) &&
	    (fe_hierarchy_name[hierarchy] != NULL)) {
		return QLatin1String(fe_hierarchy_name[hierarchy]);
	}

	return QLatin1String("");
}

static QLatin1String enumToStringPartialReception(uint32_t partialReception)
{
	const char *text = "";

	switch (partialReception) {
	case 0: text = "No"; break;
	case 1: text = "Yes"; break;
	case AUTO_PARTIAL_RECEPTION: text = "AUTO"; break;
	}

	return QLatin1String(text);
}

static QLatin1String enumToStringSoundBroadcasting(uint32_t soundBroadcasting)
{
	const char *text = "";

	switch (soundBroadcasting) {
	case 0: text = "No"; break;
	case 1: text = "Yes"; break;
	case AUTO_SOUND_BROADCASTING: text = "AUTO"; break;
	}

	return QLatin1String(text);
}

DvbChannelEditor::DvbChannelEditor(DvbChannelTableModel *model_, const DvbSharedChannel &channel_,
	QWidget *parent) : QDialog(parent), model(model_), channel(channel_)
{
	setWindowTitle(i18nc("@title:window", "Edit Channel"));

	QWidget *widget = new QWidget(this);
	QBoxLayout *mainLayout = new QVBoxLayout(widget);
	QGridLayout *gridLayout = new QGridLayout();

	audioStreamBox = NULL;

	nameEdit = new QLineEdit(widget);
	nameEdit->setText(channel->name);
	gridLayout->addWidget(nameEdit, 0, 1);

	QLabel *label = new QLabel(i18nc("@label tv channel", "Name:"), widget);
	label->setBuddy(nameEdit);
	gridLayout->addWidget(label, 0, 0);

	numberBox = new QSpinBox(widget);
	numberBox->setRange(1, 99999);
	numberBox->setValue(channel->number);
	gridLayout->addWidget(numberBox, 0, 3);

	label = new QLabel(i18nc("@label tv channel", "Number:"), widget);
	label->setBuddy(numberBox);
	gridLayout->addWidget(label, 0, 2);
	mainLayout->addLayout(gridLayout);

	QBoxLayout *boxLayout = new QHBoxLayout();

	QGroupBox *groupBox = new QGroupBox(widget);
	gridLayout = new QGridLayout(groupBox);
	gridLayout->addWidget(new QLabel(i18nc("@label tv channel", "Source:")), 0, 0);
	gridLayout->addWidget(new QLabel(channel->source), 0, 1);

	int row = 11;

	switch (channel->transponder.getTransmissionType()) {
	case DvbTransponderBase::Invalid:
		break;
	case DvbTransponderBase::DvbC: {
		const DvbCTransponder *tp = channel->transponder.as<DvbCTransponder>();
		gridLayout->addWidget(new QLabel(i18n("Frequency (MHz):")), 1, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(tp->frequency / 1000000.0)), 1, 1);
		gridLayout->addWidget(new QLabel(i18n("Symbol rate (kS/s):")), 2, 0);
		gridLayout->addWidget(new QLabel(QString::number(tp->symbolRate / 1000.0)), 2, 1);
		gridLayout->addWidget(new QLabel(i18n("Modulation:")), 3, 0);
		gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation)), 3, 1);
		gridLayout->addWidget(new QLabel(i18n("FEC rate:")), 4, 0);
		gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRate)), 4, 1);
		break;
	    }
	case DvbTransponderBase::DvbS:
	case DvbTransponderBase::DvbS2: {
		const DvbS2Transponder *tp2 = channel->transponder.as<DvbS2Transponder>();
		const DvbSTransponder *tp = channel->transponder.as<DvbSTransponder>();

		if (tp == NULL) {
			tp = tp2;
		}

		gridLayout->addWidget(new QLabel(i18n("Polarization:")), 1, 0);
		gridLayout->addWidget(new QLabel(enumToStringPolarization(tp->polarization)), 1, 1);
		gridLayout->addWidget(new QLabel(i18n("Frequency (MHz):")), 2, 0);
		gridLayout->addWidget(new QLabel(QString::number(tp->frequency / 1000.0)), 2, 1);
		gridLayout->addWidget(new QLabel(i18n("Symbol rate (kS/s):")), 3, 0);
		gridLayout->addWidget(new QLabel(QString::number(tp->symbolRate / 1000.0)), 3, 1);
		gridLayout->addWidget(new QLabel(i18n("FEC rate:")), 4, 0);
		gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRate)), 4, 1);

		if (tp2 != NULL) {
			gridLayout->addWidget(new QLabel(i18n("Modulation:")), 5, 0);
			gridLayout->addWidget(new QLabel(enumToStringModulation(tp2->modulation)), 5, 1);
			gridLayout->addWidget(new QLabel(i18n("Roll-off:")), 6, 0);
			gridLayout->addWidget(new QLabel(enumToStringRollOff(tp2->rollOff)), 6, 1);
		}

		break;
	    }
	case DvbTransponderBase::DvbT: {
		const DvbTTransponder *tp = channel->transponder.as<DvbTTransponder>();
		gridLayout->addWidget(new QLabel(i18n("Frequency (MHz):")), 1, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(tp->frequency / 1000000.0)), 1, 1);
		gridLayout->addWidget(new QLabel(i18n("Bandwidth:")), 2, 0);
		gridLayout->addWidget(new QLabel(DvbTransponderBase::bandwidthToString(tp->bandwidthHz)), 2, 1);
		gridLayout->addWidget(new QLabel(i18n("Modulation:")), 3, 0);
		gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation)), 3, 1);
		gridLayout->addWidget(new QLabel(i18n("FEC rate:")), 4, 0);
		gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRateHigh)), 4, 1);
		gridLayout->addWidget(new QLabel(i18n("FEC rate LP:")), 5, 0);
		gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRateLow)), 5, 1);
		gridLayout->addWidget(new QLabel(i18n("Transmission mode:")), 6, 0);
		gridLayout->addWidget(new QLabel(enumToStringTransmissionMode(tp->transmissionMode)), 6, 1);
		gridLayout->addWidget(new QLabel(i18n("Guard interval:")), 7, 0);
		gridLayout->addWidget(new QLabel(enumToStringGuardInterval(tp->guardInterval)), 7, 1);
		gridLayout->addWidget(new QLabel(i18n("Hierarchy:")), 8, 0);
		gridLayout->addWidget(new QLabel(enumToStringHierarchy(tp->hierarchy)), 8, 1);
		break;
	    }
	case DvbTransponderBase::DvbT2: {
		const DvbT2Transponder *tp = channel->transponder.as<DvbT2Transponder>();
		gridLayout->addWidget(new QLabel(i18n("Frequency (MHz):")), 1, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(tp->frequency / 1000000.0)), 1, 1);
		gridLayout->addWidget(new QLabel(i18n("Bandwidth:")), 2, 0);
		gridLayout->addWidget(new QLabel(DvbTransponderBase::bandwidthToString(tp->bandwidthHz)), 2, 1);
		gridLayout->addWidget(new QLabel(i18n("Modulation:")), 3, 0);
		gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation)), 3, 1);
		gridLayout->addWidget(new QLabel(i18n("FEC rate:")), 4, 0);
		gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRateHigh)), 4, 1);
		gridLayout->addWidget(new QLabel(i18n("FEC rate LP:")), 5, 0);
		gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRateLow)), 5, 1);
		gridLayout->addWidget(new QLabel(i18n("Transmission mode:")), 6, 0);
		gridLayout->addWidget(new QLabel(enumToStringTransmissionMode(tp->transmissionMode)), 6, 1);
		gridLayout->addWidget(new QLabel(i18n("Guard interval:")), 7, 0);
		gridLayout->addWidget(new QLabel(enumToStringGuardInterval(tp->guardInterval)), 7, 1);
		gridLayout->addWidget(new QLabel(i18n("Hierarchy:")), 8, 0);
		gridLayout->addWidget(new QLabel(enumToStringHierarchy(tp->hierarchy)), 8, 1);
		gridLayout->addWidget(new QLabel(i18n("PLP (stream ID):")), 9, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(tp->streamId)), 9, 1);
		break;
	    }
	case DvbTransponderBase::IsdbT: {
		const IsdbTTransponder *tp = channel->transponder.as<IsdbTTransponder>();
		row= 1;
		gridLayout->addWidget(new QLabel(i18n("Frequency (MHz):")), row, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(tp->frequency / 1000000.0)), row++, 1);
		gridLayout->addWidget(new QLabel(i18n("Bandwidth:")), row, 0);
		gridLayout->addWidget(new QLabel(DvbTransponderBase::bandwidthToString(tp->bandwidthHz)), row++, 1);
		gridLayout->addWidget(new QLabel(i18n("Transmission mode:")), row, 0);
		gridLayout->addWidget(new QLabel(enumToStringTransmissionMode(tp->transmissionMode)), row++, 1);
		gridLayout->addWidget(new QLabel(i18n("Guard interval:")), row, 0);
		gridLayout->addWidget(new QLabel(enumToStringGuardInterval(tp->guardInterval)), row++, 1);

		gridLayout->addWidget(new QLabel(i18n("Partial reception:")), row, 0);
		gridLayout->addWidget(new QLabel(enumToStringPartialReception(tp->partialReception)), row++, 1);
		gridLayout->addWidget(new QLabel(i18n("Sound broadcasting:")), row, 0);
		gridLayout->addWidget(new QLabel(enumToStringSoundBroadcasting(tp->soundBroadcasting)), row++, 1);

		if (tp->soundBroadcasting == 1) {
			gridLayout->addWidget(new QLabel(i18n("SB channel ID:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->subChannelId)), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("SB index:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->subChannelId)), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("SB count:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->sbSegmentCount)), row++, 1);
		}

		if (tp->layerEnabled[0]) {
			gridLayout->addWidget(new QLabel(i18n("Layer A Modulation:")), row, 0);
			gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation[0])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer A FEC rate:")), row, 0);
			gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRate[0])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer A segments:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->segmentCount[0])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer A interleaving:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->interleaving[0])), row++, 1);
		}
		if (tp->layerEnabled[1]) {
			gridLayout->addWidget(new QLabel(i18n("Layer B Modulation:")), row, 0);
			gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation[1])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer B FEC rate:")), row, 0);
			gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRate[1])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer B segments:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->segmentCount[1])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer B interleaving:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->interleaving[1])), row++, 1);
		}
		if (tp->layerEnabled[2]) {
			gridLayout->addWidget(new QLabel(i18n("Layer C Modulation:")), row, 0);
			gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation[2])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer C FEC rate:")), row, 0);
			gridLayout->addWidget(new QLabel(enumToStringFecRate(tp->fecRate[2])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer C segments:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->segmentCount[2])), row++, 1);
			gridLayout->addWidget(new QLabel(i18n("Layer C interleaving:")), row, 0);
			gridLayout->addWidget(new QLabel(QString::number(tp->interleaving[2])), row++, 1);
		}

		break;
	    }
	case DvbTransponderBase::Atsc: {
		const AtscTransponder *tp = channel->transponder.as<AtscTransponder>();
		gridLayout->addWidget(new QLabel(i18n("Frequency (MHz):")), 1, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(tp->frequency / 1000000.0)), 1, 1);
		gridLayout->addWidget(new QLabel(i18n("Modulation:")), 2, 0);
		gridLayout->addWidget(new QLabel(enumToStringModulation(tp->modulation)), 2, 1);
		break;
	    }
	}

	gridLayout->addWidget(new QLabel(), 10, 0, 1, 2);

	gridLayout->addItem(new QSpacerItem(0, 0), row, 0, 1, 2);
	gridLayout->setRowStretch(row, 1);
	boxLayout->addWidget(groupBox);

	groupBox = new QGroupBox(widget);
	gridLayout = new QGridLayout(groupBox);
	gridLayout->addWidget(new QLabel(i18n("Network ID:")), 0, 0);

	row = 1;

	networkIdBox = new QSpinBox(groupBox);
	networkIdBox->setRange(-1, (1 << 16) - 1);
	networkIdBox->setValue(channel->networkId);
	gridLayout->addWidget(networkIdBox, 0, 1);

	gridLayout->addWidget(new QLabel(i18n("Transport stream ID:")), row, 0);

	transportStreamIdBox = new QSpinBox(groupBox);
	transportStreamIdBox->setRange(0, (1 << 16) - 1);
	transportStreamIdBox->setValue(channel->transportStreamId);
	gridLayout->addWidget(transportStreamIdBox, row++, 1);

	gridLayout->addWidget(new QLabel(i18n("Service ID:")), row, 0);

	serviceIdBox = new QSpinBox(groupBox);
	serviceIdBox->setRange(0, (1 << 16) - 1);
	serviceIdBox->setValue(channel->serviceId);
	gridLayout->addWidget(serviceIdBox, row++, 1);

	DvbPmtSection pmtSection(channel->pmtSectionData);
	DvbPmtParser pmtParser(pmtSection);

	if (!pmtParser.audioPids.isEmpty()) {
		gridLayout->addWidget(new QLabel(i18n("Audio channel:")), row, 0);
		if (pmtParser.audioPids.count() > 1) {
			audioStreamBox = new QComboBox(groupBox);

			for (int i = 0; i < pmtParser.audioPids.size(); ++i) {
				const QPair<int, QString> &it = pmtParser.audioPids.at(i);
				QString text = QString::number(it.first);

				if (!it.second.isEmpty()) {
					QString languageString;

					if (!IsoCodes::getLanguage(it.second, &languageString))
						languageString = it.second;

					text = text + QLatin1String(" (") + languageString + QLatin1Char(')');
				}

				audioStreamBox->addItem(text);
				audioPids.append(it.first);
			}
			audioStreamBox->setCurrentIndex(audioPids.indexOf(channel->audioPid));
			gridLayout->addWidget(audioStreamBox, row++, 1);
		} else {
			const QPair<int, QString> &it = pmtParser.audioPids.at(0);
			QString text = QString::number(it.first);

			if (!it.second.isEmpty()) {
				QString languageString;

				if (!IsoCodes::getLanguage(it.second, &languageString))
					languageString = it.second;

				text = text + QLatin1String(" (") + languageString + QLatin1Char(')');
			}
			gridLayout->addWidget(new QLabel(text), row++, 1);
		}
	}

	gridLayout->addWidget(new QLabel(i18n("Scrambled:")), row, 0);
	scrambledBox = new QCheckBox(groupBox);
	scrambledBox->setChecked(channel->isScrambled);
	gridLayout->addWidget(scrambledBox, row++, 1);

	row++;

	gridLayout->addWidget(new QLabel(i18n("PMT PID:")), row, 0);
	gridLayout->addWidget(new QLabel(QString::number(channel->pmtPid)), row++, 1);

	if (pmtParser.videoPid >= 0) {
		gridLayout->addWidget(new QLabel(i18n("Video PID:")), row, 0);
		gridLayout->addWidget(new QLabel(QString::number(pmtParser.videoPid)), row++, 1);
	}

	if (!pmtParser.subtitlePids.isEmpty()) {
		gridLayout->addWidget(new QLabel(i18n("Subtitle PID:")), row, 0);
	}

	for (int i = 0; i < pmtParser.subtitlePids.size(); ++i) {
		const QPair<int, QString> &it = pmtParser.subtitlePids.at(i);
		QString languageString;

		if (!IsoCodes::getLanguage(it.second, &languageString))
			languageString = it.second;


		gridLayout->addWidget(new QLabel(QString(QLatin1String("%1 (%2)")).arg(it.first).arg(languageString)),
			row++, 1);
	}

	if (pmtParser.teletextPid != -1) {
		gridLayout->addWidget(new QLabel(i18n("Teletext PID:")), row, 0);
		gridLayout->addWidget(
			new QLabel(QString::number(pmtParser.teletextPid)), row++, 1);
	}

	gridLayout->addItem(new QSpacerItem(0, 0), 5, 0, 1, 2);
	gridLayout->setRowStretch(5, 1);
	boxLayout->addWidget(groupBox);
	mainLayout->addLayout(boxLayout);

	mainLayout = new QVBoxLayout;
	setLayout(mainLayout);
	mainLayout->addWidget(widget);

	QDialogButtonBox *buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
	connect(buttonBox, SIGNAL(accepted()), this, SLOT(accept()));
	connect(buttonBox, SIGNAL(rejected()), this, SLOT(reject()));
	mainLayout->addWidget(buttonBox);

}

DvbChannelEditor::~DvbChannelEditor()
{
}

void DvbChannelEditor::accept()
{
	DvbChannel updatedChannel = *channel;
	int oldAudioPid = channel->audioPid;

	updatedChannel.name = nameEdit->text();
	updatedChannel.number = numberBox->value();
	updatedChannel.networkId = networkIdBox->value();
	updatedChannel.transportStreamId = transportStreamIdBox->value();
	updatedChannel.serviceId = serviceIdBox->value();

	if (audioStreamBox && audioStreamBox->currentIndex() != -1) {
		updatedChannel.audioPid = audioPids.at(audioStreamBox->currentIndex());
	}

	updatedChannel.isScrambled = scrambledBox->isChecked();
	model->getChannelModel()->updateChannel(channel, updatedChannel);

	/*
	 * If a channel is being played, a change at a PID should
	 * be reflected at the played channel.
	 *
	 * TODO: add support for videos with multiple PIDs
	 */
	if (updatedChannel.audioPid != oldAudioPid)
		emit channelPidsChanged(channel);

	QDialog::accept();
}

#include "moc_dvbchanneldialog_p.cpp"
#include "moc_dvbchanneldialog.cpp"
