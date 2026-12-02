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

#include "capture-target.hpp"

#include <obs.hpp>
#include <util/dstr.h>
#include <util/windows/window-helpers.h>

#include <windows.h>

#include <algorithm>
#include <string>

namespace {

constexpr const char *kGameCapture = "game_capture";
constexpr const char *kWindowCapture = "window_capture";

/* Same encoding OBS uses for the "title:class:exe" window setting. */
std::string encodeWindowPart(const char *text)
{
	std::string out;
	for (const char *c = text ? text : ""; *c; c++) {
		if (*c == '#')
			out += "#22";
		else if (*c == ':')
			out += "#3A";
		else
			out += *c;
	}
	return out;
}

struct WindowSearch {
	QString executable;
	HWND best = nullptr;
	long long bestArea = -1;
};

BOOL CALLBACK considerWindow(HWND window, LPARAM param)
{
	auto *search = reinterpret_cast<WindowSearch *>(param);

	/* Same idea as OBS's own window list: visible, top-level, not a tool window. */
	if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER))
		return TRUE;
	const LONG_PTR style = GetWindowLongPtrW(window, GWL_STYLE);
	const LONG_PTR exStyle = GetWindowLongPtrW(window, GWL_EXSTYLE);
	if ((style & WS_CHILD) || (exStyle & WS_EX_TOOLWINDOW))
		return TRUE;

	struct dstr exe = {};
	const bool haveExe = ms_get_window_exe(&exe, window);
	const bool matches = haveExe &&
			     search->executable.compare(QString::fromUtf8(exe.array), Qt::CaseInsensitive) == 0;
	dstr_free(&exe);
	if (!matches)
		return TRUE;

	/* A game may own several windows (launcher, splash); the biggest one is the game. */
	RECT rect = {};
	GetClientRect(window, &rect);
	const long long area = static_cast<long long>(rect.right - rect.left) * (rect.bottom - rect.top);
	if (area > search->bestArea) {
		search->best = window;
		search->bestArea = area;
	}
	return TRUE;
}

/* The settings retarget() writes. capture_mode only exists on Game Capture. */
struct SettingKey {
	const char *name;
	bool isInt;
};
constexpr SettingKey kChangedKeys[] = {{"capture_mode", false}, {"window", false}, {"priority", true}};

void copyValue(obs_data_t *from, obs_data_t *to, const SettingKey &key)
{
	if (key.isInt)
		obs_data_set_int(to, key.name, obs_data_get_int(from, key.name));
	else
		obs_data_set_string(to, key.name, obs_data_get_string(from, key.name));
}

bool sameValue(obs_data_t *a, obs_data_t *b, const SettingKey &key)
{
	if (key.isInt)
		return obs_data_get_int(a, key.name) == obs_data_get_int(b, key.name);
	return strcmp(obs_data_get_string(a, key.name), obs_data_get_string(b, key.name)) == 0;
}

bool isCaptureSource(obs_source_t *source)
{
	const char *id = obs_source_get_unversioned_id(source);
	return id && (strcmp(id, kGameCapture) == 0 || strcmp(id, kWindowCapture) == 0);
}

/* The biggest visible window of the executable, or null if it has none open. */
HWND findMainWindow(const QString &executable)
{
	WindowSearch search;
	search.executable = executable;
	EnumWindows(considerWindow, reinterpret_cast<LPARAM>(&search));
	return search.best;
}

bool collectCaptureSource(void *param, obs_source_t *source)
{
	/* A deleted source can linger until its last reference goes; it is already gone for the user. */
	if (isCaptureSource(source) && !obs_source_removed(source))
		static_cast<QStringList *>(param)->append(QString::fromUtf8(obs_source_get_name(source)));
	return true;
}

} // namespace

namespace CaptureTarget {

bool exists(const QString &sourceName)
{
	if (sourceName.isEmpty())
		return false;
	OBSSourceAutoRelease source = obs_get_source_by_name(sourceName.toUtf8().constData());
	return source && isCaptureSource(source) && !obs_source_removed(source);
}

QStringList captureSourceNames()
{
	QStringList names;
	obs_enum_sources(collectCaptureSource, &names);
	std::sort(names.begin(), names.end(),
		  [](const QString &a, const QString &b) { return a.compare(b, Qt::CaseInsensitive) < 0; });
	return names;
}

bool retarget(const QString &sourceName, const QString &executable, QString &windowTitle, QString &error,
	      Change *change, bool forceReset)
{
	windowTitle.clear();

	OBSSourceAutoRelease source = obs_get_source_by_name(sourceName.toUtf8().constData());
	if (!source) {
		error = QStringLiteral("source '%1' was not found").arg(sourceName);
		return false;
	}

	const char *id = obs_source_get_unversioned_id(source);
	const bool isGameCapture = id && strcmp(id, kGameCapture) == 0;
	const bool isWindowCapture = id && strcmp(id, kWindowCapture) == 0;
	if (!isGameCapture && !isWindowCapture) {
		error = QStringLiteral("'%1' is not a Game Capture or Window Capture source").arg(sourceName);
		return false;
	}

	const HWND best = findMainWindow(executable);

	struct dstr title = {};
	struct dstr cls = {};
	if (best) {
		ms_get_window_title(&title, best);
		ms_get_window_class(&cls, best);
		windowTitle = QString::fromUtf8(title.array ? title.array : "");
	}

	/* With exe priority OBS matches any window of this executable, so the title and
	   class only break ties; leaving them empty still works before the window opens. */
	const std::string window = encodeWindowPart(title.array) + ":" + encodeWindowPart(cls.array) + ":" +
				   encodeWindowPart(executable.toUtf8().constData());
	dstr_free(&title);
	dstr_free(&cls);

	OBSDataAutoRelease settings = obs_data_create();
	if (isGameCapture)
		obs_data_set_string(settings, "capture_mode", "window");
	obs_data_set_string(settings, "window", window.c_str());
	obs_data_set_int(settings, "priority", WINDOW_PRIORITY_EXE);

	if (change) {
		/* Remember only what the source set itself, so defaults stay defaults when it is put back. */
		OBSDataAutoRelease current = obs_source_get_settings(source);
		change->sourceName = sourceName;
		change->original = OBSData(obs_data_create());
		change->applied = OBSData(obs_data_create());
		obs_data_release(change->original);
		obs_data_release(change->applied);
		for (const SettingKey &key : kChangedKeys) {
			if (!obs_data_has_user_value(settings, key.name))
				continue;
			copyValue(settings, change->applied, key);
			if (obs_data_has_user_value(current, key.name))
				copyValue(current, change->original, key);
		}
	}

	if (forceReset && isGameCapture) {
		/* Game Capture only starts over when its window settings change; Window Capture
		   starts over on every update. Clear the window first so the real update below
		   counts as a change. */
		OBSDataAutoRelease cleared = obs_data_create();
		obs_data_set_string(cleared, "window", "");
		obs_source_update(source, cleared);
	}
	obs_source_update(source, settings);
	return true;
}

bool findGameWindow(const QString &executable, QString &windowTitle)
{
	windowTitle.clear();
	const HWND best = findMainWindow(executable);
	if (!best)
		return false;
	struct dstr title = {};
	ms_get_window_title(&title, best);
	windowTitle = QString::fromUtf8(title.array ? title.array : "");
	dstr_free(&title);
	return true;
}

HookState hookState(const QString &sourceName)
{
	HookState state;
	OBSSourceAutoRelease source = obs_get_source_by_name(sourceName.toUtf8().constData());
	if (!source || !isCaptureSource(source) || obs_source_removed(source))
		return state;

	state.exists = true;
	state.showing = obs_source_showing(source);

	calldata_t data = {};
	if (proc_handler_call(obs_source_get_proc_handler(source), "get_hooked", &data))
		state.hooked = calldata_bool(&data, "hooked");
	calldata_free(&data);
	return state;
}

bool stillApplied(const Change &change)
{
	OBSSourceAutoRelease source = obs_get_source_by_name(change.sourceName.toUtf8().constData());
	if (!source || !isCaptureSource(source) || obs_source_removed(source))
		return false;

	OBSDataAutoRelease current = obs_source_get_settings(source);
	for (const SettingKey &key : kChangedKeys) {
		if (obs_data_has_user_value(change.applied, key.name) && !sameValue(current, change.applied, key))
			return false;
	}
	return true;
}

RestoreResult restore(const Change &change)
{
	OBSSourceAutoRelease source = obs_get_source_by_name(change.sourceName.toUtf8().constData());
	if (!source || !isCaptureSource(source) || obs_source_removed(source))
		return RestoreResult::SourceGone;

	if (!stillApplied(change))
		return RestoreResult::ChangedByUser;

	OBSDataAutoRelease current = obs_source_get_settings(source);
	/* Edit the source's own settings so a key it never set goes back to its default. */
	for (const SettingKey &key : kChangedKeys) {
		if (!obs_data_has_user_value(change.applied, key.name))
			continue;
		if (obs_data_has_user_value(change.original, key.name))
			copyValue(change.original, current, key);
		else
			obs_data_unset_user_value(current, key.name);
	}
	obs_source_update(source, nullptr);
	return RestoreResult::Restored;
}

OBSData Change::toData() const
{
	OBSDataAutoRelease data = obs_data_create();
	obs_data_set_string(data, "source", sourceName.toUtf8().constData());
	obs_data_set_obj(data, "original", original);
	obs_data_set_obj(data, "applied", applied);
	return OBSData(data.Get());
}

Change Change::fromData(obs_data_t *data)
{
	Change change;
	if (!data)
		return change;
	change.sourceName = QString::fromUtf8(obs_data_get_string(data, "source"));
	OBSDataAutoRelease original = obs_data_get_obj(data, "original");
	OBSDataAutoRelease applied = obs_data_get_obj(data, "applied");
	change.original = OBSData(original ? original.Get() : nullptr);
	change.applied = OBSData(applied ? applied.Get() : nullptr);
	if (!change.original) {
		change.original = OBSData(obs_data_create());
		obs_data_release(change.original);
	}
	return change;
}

} // namespace CaptureTarget
