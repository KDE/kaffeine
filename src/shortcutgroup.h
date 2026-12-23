/* SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Groups the actions of a KActionCollection into named categories, so
 * that the Configure Keyboard Shortcuts dialog shows the shortcuts
 * grouped per category instead of listing them all under a single
 * node with the application name.
 */

#pragma once

#include <KActionCategory>
#include <KActionCollection>
#include <QHash>

/*
 * Adds the action to the collection under the given category. The
 * category is implemented as a KActionCategory, which the Configure
 * Keyboard Shortcuts dialog uses to organize the actions.
 */
inline QAction *addCategoryAction(KActionCollection *collection,
				  const QString &category, const QString &name,
				  QAction *action)
{
	static QHash<QString, KActionCategory *> categories;

	KActionCategory *cat = categories.value(category);
	if (!cat) {
		cat = new KActionCategory(category, collection);
		categories.insert(category, cat);
	}

	return cat->addAction(name, action);
}