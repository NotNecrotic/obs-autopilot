/*
Autopilot
Copyright (C) 2026 Necrotic

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#pragma once

#include <QString>
#include <QStringList>

#include <obs.hpp>

/* Points OBS Game Capture / Window Capture sources at a game's window. */
namespace CaptureTarget {

/* Names of every Game Capture and Window Capture source, sorted. */
QStringList captureSourceNames();

/* True if a Game Capture or Window Capture source with this name exists. */
bool exists(const QString &sourceName);

/* The settings retarget() changed on a source, so they can be put back afterwards. */
struct Change {
	QString sourceName;
	OBSData original; /* The source's own values for the changed keys; keys it left at default are absent. */
	OBSData applied;  /* The values retarget() wrote. */

	bool isValid() const { return !sourceName.isEmpty() && applied; }

	/* For saving in the plugin config, so a change survives OBS closing mid-session. */
	OBSData toData() const;
	static Change fromData(obs_data_t *data);
};

/*
 * Sets the named source to capture the window of the given executable,
 * matching by executable so it keeps working if the game changes its title.
 * Works even if the game hasn't opened its window yet. On success returns true,
 * sets windowTitle (empty if no window was found) and, if change is not null,
 * what was changed; otherwise sets error. forceReset makes the source drop its
 * current capture attempt and search for the window again even if nothing changed.
 */
bool retarget(const QString &sourceName, const QString &executable, QString &windowTitle, QString &error,
	      Change *change = nullptr, bool forceReset = false);

/* Whether the executable has a window open now; if so, windowTitle is the title of its main window. */
bool findGameWindow(const QString &executable, QString &windowTitle);

struct HookState {
	bool exists = false;  /* The source is there and is a Game Capture or Window Capture source. */
	bool showing = false; /* It is in a scene OBS is showing; capture sources only try to hook then. */
	bool hooked = false;  /* It is capturing a window right now. */
};

/* Asks the source whether it is capturing (OBS's get_hooked). */
HookState hookState(const QString &sourceName);

/* True if the source still has the settings retarget() wrote, i.e. nobody has edited them since. */
bool stillApplied(const Change &change);

enum class RestoreResult {
	Restored,
	SourceGone,    /* The source was deleted (or is no longer a capture source). */
	ChangedByUser, /* Someone edited the changed settings since; they are left alone. */
};

/* Puts back what retarget() changed, unless the source was edited in the meantime. */
RestoreResult restore(const Change &change);

} // namespace CaptureTarget
