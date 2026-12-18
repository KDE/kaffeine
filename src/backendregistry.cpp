/*
 * backendregistry.cpp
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

#include "backendregistry.h"

#include <KConfigGroup>
#include <KSharedConfig>

#include <QHash>

/*
 * Use a nameless namespace to make function static.
 * That makes it safe regardless of static-initialiser order
 * across translation units.
 */
using Registry = QHash<QString, MediaBackendFactory>;

static Registry &registry()
{
	static Registry backends;
	return backends;
}

void registerMediaBackend(const QString &name, MediaBackendFactory factory)
{
	registry().insert(name, factory);
}

AbstractMediaWidget *createMediaBackend(const QString &name, QWidget *parent)
{
	const Registry &backends = registry();
	auto it = backends.constFind(name);

	if (it == backends.constEnd())
		return NULL;

	return it.value()(parent);
}

QStringList availableMediaBackends()
{
	QStringList names = registry().keys();
	names.sort();

	return names;
}

QString requestedMediaBackendName()
{
	const QString name = qEnvironmentVariable("KAFFEINE_BACKEND");
	if (!name.isEmpty())
		return name;

	const QStringList available = availableMediaBackends();
	const QString configured = KSharedConfig::openConfig(QStringLiteral("kaffeinerc"))
		->group("MediaObject")
		.readEntry("Backend", QString());

	if (!configured.isEmpty() && available.contains(configured))
		return configured;

	if (available.contains(QStringLiteral("vlc")))
		return QStringLiteral("vlc");

	return available.first();
}

QString effectiveMediaBackendName()
{
	const QString requested = requestedMediaBackendName();
	const QStringList available = availableMediaBackends();

	if (available.contains(requested))
		return requested;

	if (available.contains(QStringLiteral("vlc")))
		return QStringLiteral("vlc");

	if (!available.isEmpty())
		return available.first();

	return requested;
}
