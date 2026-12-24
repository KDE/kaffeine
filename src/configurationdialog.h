/*
 * configurationdialog.h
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

#ifndef CONFIGURATIONDIALOG_H
#define CONFIGURATIONDIALOG_H

#include <KPageDialog>
#include <config-kaffeine.h>
#include <QMutex>

class QSpinBox;
class QString;
class QComboBox;
class QLineEdit;

class Log
{
public:
	Log() {};
	void storeLog(QString &newlog)
	{
		QMutexLocker locker(mutex());
		log.append(newlog);
	}
	QString getLog()
	{
		QMutexLocker locker(mutex());
		return log;
	}
private:
	// Heap-allocated and deliberately never destroyed: the message
	// handler can run at any point of the program life, including during
	// static initialization and destruction, where a static QMutex object
	// would not yet be constructed (or would already be destroyed).
	static QMutex *mutex()
	{
		static QMutex *m = new QMutex();
		return m;
	}
	static QString log;
};



class ConfigurationDialog : public KPageDialog
{
	Q_OBJECT
public:
	explicit ConfigurationDialog(QWidget *parent);
	~ConfigurationDialog();

	void accept() override;

private slots:
	void showDmesg();

private:
	QComboBox *startupDisplayModeBox;
	QSpinBox *shortSkipBox;
	QSpinBox *longSkipBox;
	QLineEdit *libVlcArguments;
	QComboBox *backendBox;
#if HAVE_FFMPEG_BACKEND
	QComboBox *ffmpegGpuBox;
	QSpinBox *subtitleCapBox;
#endif
};

#endif /* CONFIGURATIONDIALOG_H */
