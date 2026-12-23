/*
 * configurationdialog.cpp
 *
 * Copyright (C) 2011 Christoph Pfister <christophpfister@gmail.com>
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

#include <KConfigGroup>
#include <KLocalizedString>
#include <KMessageBox>
#include <KSharedConfig>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QList>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>

#include <config-kaffeine.h>

#if HAVE_FFMPEG_BACKEND
#include "backend-ffmpeg/ffmpegaccelerator.h"
#endif
#include "backendregistry.h"
#include "configuration.h"
#include "configurationdialog.h"
#include "configurationdialog_p.h"

QString Log::log;

ConfigurationDialog::ConfigurationDialog(QWidget *parent) : KPageDialog(parent)
{
	setWindowTitle(i18nc("@title:window", "Configure Kaffeine"));

	QWidget *widget = new QWidget(this);
	QGridLayout *gridLayout = new QGridLayout(widget);

	startupDisplayModeBox = new QComboBox(widget);
	startupDisplayModeBox->addItem(i18nc("@item:inlistbox 'Startup display mode:'",
		"Normal Mode"));
	startupDisplayModeBox->addItem(i18nc("@item:inlistbox 'Startup display mode:'",
		"Minimal Mode"));
	startupDisplayModeBox->addItem(i18nc("@item:inlistbox 'Startup display mode:'",
		"Full Screen Mode"));
	startupDisplayModeBox->addItem(i18nc("@item:inlistbox 'Startup display mode:'",
		"Remember Last Setting"));
	startupDisplayModeBox->setCurrentIndex(Configuration::instance()->getStartupDisplayMode());
	gridLayout->addWidget(startupDisplayModeBox, 0, 1);

	QLabel *label = new QLabel(i18nc("@label:listbox", "Startup display mode:"), widget);
	label->setBuddy(startupDisplayModeBox);
	gridLayout->addWidget(label, 0, 0);

	shortSkipBox = new QSpinBox(widget);
	shortSkipBox->setRange(1, 600);
	shortSkipBox->setValue(Configuration::instance()->getShortSkipDuration());
	gridLayout->addWidget(shortSkipBox, 1, 1);

	label = new QLabel(i18nc("@label:spinbox", "Short skip duration:"), widget);
	label->setBuddy(shortSkipBox);
	gridLayout->addWidget(label, 1, 0);

	longSkipBox = new QSpinBox(widget);
	longSkipBox->setRange(1, 600);
	longSkipBox->setValue(Configuration::instance()->getLongSkipDuration());
	gridLayout->addWidget(longSkipBox, 2, 1);

	label = new QLabel(i18nc("@label:spinbox", "Long skip duration:"), widget);
	label->setBuddy(longSkipBox);
	gridLayout->addWidget(label, 2, 0);

	backendBox = new QComboBox(widget);
	foreach (const QString &backend, availableMediaBackends()) {
		QString display = backend;
#if HAVE_FFMPEG_BACKEND
		if (backend == QLatin1String("ffmpeg"))
			display = i18nc("@item:inlistbox", "ffmpeg (EXPERIMENTAL)");
#endif
		backendBox->addItem(display, backend);
	}

	label = new QLabel(i18nc("@label:listbox", "Media backend:"), widget);
	label->setBuddy(backendBox);
	gridLayout->addWidget(backendBox, 3, 1);
	gridLayout->addWidget(label, 3, 0);

	// The environment variable wins over the config file, as at startup.
	QString currentBackend = qEnvironmentVariable("KAFFEINE_BACKEND");

	if (currentBackend.isEmpty())
		currentBackend = KSharedConfig::openConfig()->group("MediaObject")
			          .readEntry("Backend", QStringLiteral("vlc"));

	int backendIndex = backendBox->findData(currentBackend);

	if (backendIndex < 0)
		backendIndex = backendBox->findData(QStringLiteral("vlc"));

	if (backendIndex >= 0)
		backendBox->setCurrentIndex(backendIndex);

	gridLayout->setRowStretch(4, 1);

	KPageWidgetItem *page = new KPageWidgetItem(widget, i18nc("@title:group", "General"));
	page->setIcon(QIcon::fromTheme(QLatin1String("configure"), QIcon(":configure")));
	addPage(page);

	widget = new QWidget(this);
	gridLayout = new QGridLayout(widget);

	label = new QLabel(i18nc("@label:textbox", "Log messages:"), widget);
	gridLayout->addWidget(label, 0, 0);

	QPushButton *pushButton = new QPushButton(i18nc("@action:button", "Show dmesg"));
	pushButton->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
	connect(pushButton, SIGNAL(clicked()), this, SLOT(showDmesg()));
	gridLayout->addWidget(pushButton, 0, 1);

	// TODO: add later a way to show the Kaffeine logs here
	Log newLog;
	QPlainTextEdit *textEdit = new QPlainTextEdit(widget);
	textEdit->setPlainText(newLog.getLog());
	textEdit->setReadOnly(true);
	gridLayout->addWidget(textEdit);
	gridLayout->addWidget(textEdit, 1, 0, 1, 2);
	gridLayout->setRowStretch(2, 0);

	page = new KPageWidgetItem(widget, i18nc("@title:group", "Diagnostics"));
	page->setIcon(QIcon::fromTheme(QLatin1String("page-zoom"), QIcon(":page-zoom")));
	addPage(page);

	// libVLC arguments config
	widget = new QWidget(this);
	gridLayout = new QGridLayout(widget);

	label = new QLabel(i18nc("@label:textbox", "LibVLC arguments:"), widget);
	gridLayout->addWidget(label, 0, 0);

	libVlcArguments = new QLineEdit(widget);
	libVlcArguments->setText(Configuration::instance()->getLibVlcArguments());
	gridLayout->addWidget(libVlcArguments, 1, 0);

	label = new QLabel(i18nc("@label:textbox", "NOTE: Kaffeine should be restarted for the new arguments to take effect"), widget);
	gridLayout->addWidget(label, 2, 0);

	gridLayout->setRowStretch(3, 1);

	page = new KPageWidgetItem(widget, i18nc("@title:group", "libVLC"));
	page->setIcon(QIcon::fromTheme(QLatin1String("video-television"), QIcon(":video-television")));
	addPage(page);

	// FFmpeg backend options
#if HAVE_FFMPEG_BACKEND
	widget = new QWidget(this);
	gridLayout = new QGridLayout(widget);

	label = new QLabel(i18nc("@label:listbox", "GPU acceleration:"), widget);
	ffmpegGpuBox = new QComboBox(widget);
	ffmpegGpuBox->addItem(i18nc("@item:inlistbox", "Auto (all video devices)"), QString());
	ffmpegGpuBox->addItem(i18nc("@item:inlistbox", "Disabled"), QStringLiteral("none"));
	const QList<FfmpegGpuInfo> gpus = ffmpegVideoGpus();
	for (int i = 0; i < gpus.size(); ++i) {
		QString text = i18nc("@item:inlistbox", "GPU %1: %2", i, gpus.at(i).renderNode);
		if (gpus.at(i).displayConnected)
			text += i18nc("@item:inlistbox", " (display connected)");
		ffmpegGpuBox->addItem(text, QStringLiteral("GPU%1").arg(i));
	}
	int gpuIndex = ffmpegGpuBox->findData(Configuration::instance()->getFfmpegGpuSelector());
	if (gpuIndex < 0)
		gpuIndex = ffmpegGpuBox->findData(QString());
	ffmpegGpuBox->setCurrentIndex(gpuIndex);
	label->setBuddy(ffmpegGpuBox);
	gridLayout->addWidget(label, 0, 0);
	gridLayout->addWidget(ffmpegGpuBox, 0, 1);

	label = new QLabel(i18nc("@label:spinbox", "Maximum subtitle display time:"), widget);
	subtitleCapBox = new QSpinBox(widget);
	subtitleCapBox->setRange(0, 600);
	subtitleCapBox->setValue(Configuration::instance()->getSubtitleMaxDisplaySec());
	subtitleCapBox->setSuffix(i18nc("@item:units", " s"));
	subtitleCapBox->setToolTip(i18nc("@info:tooltip",
					"A subtitle page leaves the screen after this time even when "
					"no newer page replaces it. 0 disables the cap."));
	label->setBuddy(subtitleCapBox);
	gridLayout->addWidget(label, 1, 0);
	gridLayout->addWidget(subtitleCapBox, 1, 1);

	gridLayout->setRowStretch(2, 1);

	page = new KPageWidgetItem(widget, i18nc("@title:group", "FFmpeg"));
	page->setIcon(QIcon::fromTheme(QLatin1String("video-x")));
	addPage(page);
#endif

	resize(100 * fontMetrics().averageCharWidth(), 28 * fontMetrics().height());
}

ConfigurationDialog::~ConfigurationDialog()
{
}

void ConfigurationDialog::accept()
{
	Configuration *configuration = Configuration::instance();
	configuration->setStartupDisplayMode(startupDisplayModeBox->currentIndex());
	configuration->setShortSkipDuration(shortSkipBox->value());
	configuration->setLongSkipDuration(longSkipBox->value());
	configuration->setLibVlcArguments(libVlcArguments->text());
#if HAVE_FFMPEG_BACKEND
	configuration->setFfmpegGpuSelector(ffmpegGpuBox->currentData().toString());
	configuration->setSubtitleMaxDisplaySec(subtitleCapBox->value());
#endif

	const QString backend = backendBox->currentData().toString();
	const KSharedConfig::Ptr config = KSharedConfig::openConfig();
	KConfigGroup group(config, QStringLiteral("MediaObject"));

	if (backend != group.readEntry("Backend", QStringLiteral("vlc")))
		KMessageBox::information(this,
			i18n("The new media backend setting will be applied after you restart Kaffeine."),
			i18nc("@title:window", "Media backend"));

	group.writeEntry("Backend", backend);

	/*
	 * The selection takes effect at the next start: main.cpp picks the
	 * backend then, and adapts the Qt platform to it (libVLC needs X11
	 * under Wayland, the FFmpeg backend works natively).
	 */
	KPageDialog::accept();
}

void ConfigurationDialog::showDmesg()
{
	QDialog *dialog = new DmesgDialog(this);
	dialog->setAttribute(Qt::WA_DeleteOnClose, true);
	dialog->setModal(true);
	dialog->show();
}

DmesgDialog::DmesgDialog(QWidget *parent) : QDialog(parent)
{
	QDialogButtonBox *buttonBox = new QDialogButtonBox(QDialogButtonBox::Close);
	QWidget *mainWidget = new QWidget(this);
	QVBoxLayout *mainLayout = new QVBoxLayout;
	setLayout(mainLayout);
	connect(buttonBox, SIGNAL(accepted()), this, SLOT(accept()));
	connect(buttonBox, SIGNAL(rejected()), this, SLOT(reject()));
	setWindowTitle(i18nc("@title:window", "dmesg"));

	dmesgProcess = new QProcess(this);
	dmesgProcess->setProcessChannelMode(QProcess::MergedChannels);
	connect(dmesgProcess, SIGNAL(readyRead()), this, SLOT(readyRead()));
	dmesgProcess->setProgram(QLatin1String("dmesg"));
	dmesgProcess->start(QIODevice::ReadOnly);

	dmesgTextEdit = new QPlainTextEdit(this);
	dmesgTextEdit->setLineWrapMode(QPlainTextEdit::NoWrap);
	dmesgTextEdit->setReadOnly(true);

	mainLayout->addWidget(dmesgTextEdit);
	mainLayout->addWidget(mainWidget);
	mainLayout->addWidget(buttonBox);

	resize(100 * fontMetrics().averageCharWidth(), 28 * fontMetrics().height());
}

DmesgDialog::~DmesgDialog()
{
}

void DmesgDialog::readyRead()
{
	dmesgTextEdit->setPlainText(dmesgTextEdit->toPlainText() +
		QString::fromLocal8Bit(dmesgProcess->readAll().constData()));
}

#include "moc_configurationdialog_p.cpp"
#include "moc_configurationdialog.cpp"
