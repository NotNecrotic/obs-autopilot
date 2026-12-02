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

#include "auto-recorder.hpp"

#include <obs-module.h>
#include <obs.hpp>

#include <QDir>
#include <QMetaObject>

#include <algorithm>

#include "capture-target.hpp"
#include "plugin-support.h"
#include "process-scanner.hpp"

namespace {

/* Ticks are scheduled every check_interval seconds; allow a little jitter so a
   2 s delay with a 2 s interval fires on the next tick instead of the one after. */
constexpr qint64 kTickSlackMs = 250;
/* How long to wait for OBS to confirm a start/stop before giving up. */
constexpr qint64 kStartTimeoutMs = 15000;
constexpr qint64 kStopTimeoutMs = 30000;
/* How long a capture source may go without capturing an open game window before it is pointed at
   the window again. Doubles after each try, up to kMaxCaptureWaitMs. */
constexpr qint64 kCaptureWaitMs = 15000;
constexpr qint64 kMaxCaptureWaitMs = 60000;

const char *kHotkeyName = "Autopilot.ToggleAutomation";

QByteArray utf8(const QString &text)
{
	return text.toUtf8();
}

QString currentSceneName()
{
	OBSSourceAutoRelease scene = obs_frontend_get_current_scene();
	return scene ? QString::fromUtf8(obs_source_get_name(scene)) : QString();
}

} // namespace

AutoRecorder::AutoRecorder(QObject *parent) : QObject(parent)
{
	obs_data_array_t *hotkeyData = nullptr;
	obs_data_t *restoreData = nullptr;
	cfg = Config::load(&hotkeyData, &restoreData);
	capturedChange = CaptureTarget::Change::fromData(restoreData);
	obs_data_release(restoreData);

	toggleHotkey = obs_hotkey_register_frontend(kHotkeyName, obs_module_text("Hotkey.ToggleAutomation"),
						    &AutoRecorder::toggleHotkeyPressed, this);
	if (hotkeyData) {
		obs_hotkey_load(toggleHotkey, hotkeyData);
		obs_data_array_release(hotkeyData);
	}

	timer.setTimerType(Qt::CoarseTimer);
	connect(&timer, &QTimer::timeout, this, &AutoRecorder::tick);

	sourcesChangedTimer.setSingleShot(true);
	sourcesChangedTimer.setInterval(0);
	connect(&sourcesChangedTimer, &QTimer::timeout, this, &AutoRecorder::captureSourcesChanged);

	signal_handler_t *handler = obs_get_signal_handler();
	signal_handler_connect(handler, "source_create", &AutoRecorder::sourceListChanged, this);
	signal_handler_connect(handler, "source_remove", &AutoRecorder::sourceListChanged, this);
	signal_handler_connect(handler, "source_rename", &AutoRecorder::sourceRenamed, this);
}

AutoRecorder::~AutoRecorder()
{
	signal_handler_t *handler = obs_get_signal_handler();
	signal_handler_disconnect(handler, "source_create", &AutoRecorder::sourceListChanged, this);
	signal_handler_disconnect(handler, "source_remove", &AutoRecorder::sourceListChanged, this);
	signal_handler_disconnect(handler, "source_rename", &AutoRecorder::sourceRenamed, this);
	timer.stop();
	pathOverride.restore();
	if (toggleHotkey != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(toggleHotkey);
}

void AutoRecorder::start()
{
	if (started)
		return;
	started = true;

	obs_log(LOG_INFO, "watching %lld game(s), checking every %d s, automation %s",
		static_cast<long long>(cfg.games.size()), cfg.checkInterval,
		cfg.automationEnabled ? "enabled" : "paused");

	if (capturedChange.isValid()) {
		obs_log(LOG_INFO, "OBS closed during the last session; putting the capture source back");
		restoreCapture();
	}

	restartTimer();
	tick();
}

void AutoRecorder::shutdown()
{
	timer.stop();
	started = false;
	pathOverride.restore();
	saveConfig();
}

void AutoRecorder::restartTimer()
{
	timer.start(cfg.checkInterval * 1000);
}

void AutoRecorder::saveConfig()
{
	obs_data_array_t *hotkeyData = nullptr;
	if (toggleHotkey != OBS_INVALID_HOTKEY_ID)
		hotkeyData = obs_hotkey_save(toggleHotkey);
	const OBSData restoreData = capturedChange.isValid() ? capturedChange.toData() : OBSData();
	Config::save(cfg, hotkeyData, restoreData);
	obs_data_array_release(hotkeyData);
}

void AutoRecorder::setConfig(const PluginConfig &config)
{
	const bool wasEnabled = cfg.automationEnabled;
	cfg = config;
	cfg.automationEnabled = wasEnabled;
	saveConfig();

	/* A pending start may belong to a game that was just removed or re-timed. */
	if (phase == Phase::Pending)
		resetToIdle();

	if (started) {
		restartTimer();
		tick();
	}
	emit configChanged();
	emit statusChanged();
}

void AutoRecorder::setAutomationEnabled(bool enabled)
{
	if (cfg.automationEnabled == enabled)
		return;

	cfg.automationEnabled = enabled;
	obs_log(LOG_INFO, "automation %s", enabled ? "resumed" : "paused");
	saveConfig();

	if (started)
		tick();
	emit statusChanged();
}

/* OBS sends source signals from whichever thread made the change; handle them on the UI thread.
   Anything still queued when the recorder is deleted is dropped by Qt. */
void AutoRecorder::sourceListChanged(void *data, calldata_t *)
{
	auto *self = static_cast<AutoRecorder *>(data);
	QMetaObject::invokeMethod(self, [self]() { self->sourcesChangedTimer.start(); }, Qt::QueuedConnection);
}

void AutoRecorder::sourceRenamed(void *data, calldata_t *params)
{
	auto *self = static_cast<AutoRecorder *>(data);
	const QString from = QString::fromUtf8(calldata_string(params, "prev_name"));
	const QString to = QString::fromUtf8(calldata_string(params, "new_name"));
	QMetaObject::invokeMethod(self, [self, from, to]() { self->followRename(from, to); }, Qt::QueuedConnection);
}

void AutoRecorder::followRename(const QString &from, const QString &to)
{
	bool changed = false;
	if (!from.isEmpty() && cfg.captureSource == from) {
		cfg.captureSource = to;
		changed = true;
	}
	for (GameEntry &game : cfg.games) {
		if (!from.isEmpty() && game.captureSource == from) {
			game.captureSource = to;
			changed = true;
		}
	}
	if (!from.isEmpty() && capturedChange.sourceName == from) {
		capturedChange.sourceName = to;
		saveConfig();
	}

	if (changed) {
		obs_log(LOG_INFO, "capture source '%s' was renamed to '%s'; settings updated", utf8(from).constData(),
			utf8(to).constData());
		saveConfig();
		emit captureSourceRenamed(from, to);
		emit configChanged();
	}
	sourcesChangedTimer.start();
}

void AutoRecorder::toggleHotkeyPressed(void *data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;

	/* Hotkeys fire on OBS's hotkey thread; hop over to the UI thread. */
	auto *self = static_cast<AutoRecorder *>(data);
	QMetaObject::invokeMethod(
		self, [self]() { self->setAutomationEnabled(!self->automationEnabled()); }, Qt::QueuedConnection);
}

void AutoRecorder::resetToIdle()
{
	phase = Phase::Idle;
	activeGame.clear();
	outputDir.clear();
	countdownDelay = 0;
	recordingClock.invalidate();
}

const GameEntry *AutoRecorder::firstRunningGame(const QSet<QString> &running) const
{
	for (const GameEntry &game : cfg.games) {
		const QString exe = game.executable.toLower();
		if (exe == suppressedGame)
			continue;
		if (running.contains(exe))
			return &game;
	}
	return nullptr;
}

int AutoRecorder::remainingSeconds(int delaySeconds) const
{
	const qint64 remainingMs = delaySeconds * 1000LL - phaseClock.elapsed();
	if (remainingMs <= 0)
		return 0;
	return static_cast<int>((remainingMs + 999) / 1000);
}

void AutoRecorder::tick()
{
	/* Safety nets in case OBS never reports back. */
	if (phase == Phase::Starting && phaseClock.elapsed() > kStartTimeoutMs) {
		obs_log(LOG_WARNING, "OBS did not start recording for %s; not retrying until it is restarted",
			utf8(activeGame).constData());
		pathOverride.restore();
		suppressedGame = activeGame.toLower();
		resetToIdle();
	} else if (phase == Phase::StopRequested && phaseClock.elapsed() > kStopTimeoutMs) {
		obs_log(LOG_WARNING, "OBS did not confirm the recording stopped");
		resetToIdle();
	}
	if (phase != Phase::Starting)
		pathOverride.restore();

	lastRunning = ProcessScanner::runningExecutables();
	if (!suppressedGame.isEmpty() && !lastRunning.contains(suppressedGame)) {
		obs_log(LOG_INFO, "%s closed; it will be recorded again next launch", utf8(suppressedGame).constData());
		suppressedGame.clear();
	}

	/* A game whose recording was stopped by hand keeps its scene until it closes. */
	if (!sceneOwner.isEmpty() && phase == Phase::Idle && !lastRunning.contains(sceneOwner))
		returnToPreviousScene();
	if (capturedChange.isValid() && (phase == Phase::Idle || phase == Phase::Pending) &&
	    !lastRunning.contains(captureOwner))
		restoreCapture();
	/* Runs while paused too: pausing doesn't stop a recording that is already going. */
	watchCapture();

	if (!cfg.automationEnabled) {
		/* Pausing never stops a recording; it just freezes the countdowns. */
		if (phase == Phase::Pending)
			resetToIdle();
		else if (phase == Phase::Stopping)
			phase = Phase::Recording;
		emit statusChanged();
		return;
	}

	switch (phase) {
	case Phase::Idle:
	case Phase::Pending: {
		if (obs_frontend_recording_active()) {
			/* The user is recording on their own; don't interfere. */
			resetToIdle();
			break;
		}

		const GameEntry *game = firstRunningGame(lastRunning);
		if (!game) {
			resetToIdle();
			break;
		}

		if (phase != Phase::Pending || activeGame.compare(game->executable, Qt::CaseInsensitive) != 0) {
			phase = Phase::Pending;
			activeGame = game->executable;
			countdownDelay = cfg.startDelay;
			phaseClock.restart();
			obs_log(LOG_INFO, "%s detected, recording in %d s", utf8(activeGame).constData(),
				countdownDelay);
		}

		if (phaseClock.elapsed() + kTickSlackMs >= countdownDelay * 1000LL)
			beginRecording(*game);
		break;
	}

	case Phase::Recording:
	case Phase::Stopping: {
		if (lastRunning.contains(activeGame.toLower())) {
			phase = Phase::Recording;
			break;
		}

		if (phase != Phase::Stopping) {
			phase = Phase::Stopping;
			countdownDelay = cfg.stopDelay;
			phaseClock.restart();
			obs_log(LOG_INFO, "%s closed, stopping in %d s", utf8(activeGame).constData(), countdownDelay);
		}

		if (phaseClock.elapsed() + kTickSlackMs >= countdownDelay * 1000LL)
			endRecording();
		break;
	}

	case Phase::Starting:
	case Phase::StopRequested:
		break;
	}

	emit statusChanged();
}

void AutoRecorder::switchToGameScene(const GameEntry &game)
{
	if (game.scene.isEmpty())
		return;

	OBSSourceAutoRelease source = obs_get_source_by_name(utf8(game.scene).constData());
	if (!source || !obs_scene_from_source(source)) {
		obs_log(LOG_WARNING, "scene '%s' for %s was not found; keeping the current scene",
			utf8(game.scene).constData(), utf8(game.executable).constData());
		return;
	}

	const QString current = currentSceneName();
	if (current == game.scene)
		return;

	/* If an earlier session's scene is still up (game switched to another game),
	   keep the original scene as the one to return to. */
	if (sceneOwner.isEmpty() || current != gameScene)
		previousScene = current;
	gameScene = game.scene;
	sceneOwner = game.executable.toLower();

	obs_frontend_set_current_scene(source);
}

void AutoRecorder::returnToPreviousScene()
{
	const QString previous = previousScene;
	const QString expected = gameScene;
	previousScene.clear();
	gameScene.clear();
	sceneOwner.clear();

	if (previous.isEmpty())
		return;

	/* The user picked another scene during the session; leave their choice alone. */
	if (currentSceneName() != expected)
		return;

	OBSSourceAutoRelease source = obs_get_source_by_name(utf8(previous).constData());
	if (!source || !obs_scene_from_source(source)) {
		obs_log(LOG_INFO, "previous scene '%s' no longer exists; staying on '%s'", utf8(previous).constData(),
			utf8(expected).constData());
		return;
	}

	obs_log(LOG_INFO, "switching back to scene '%s'", utf8(previous).constData());
	obs_frontend_set_current_scene(source);
}

void AutoRecorder::pointCaptureAtGame(const GameEntry &game, bool forceReset)
{
	/* Settings shows a game whose own source was deleted as using the default; do the same here. */
	QString sourceName = cfg.captureSourceFor(game);
	if (sourceName != cfg.captureSource && !CaptureTarget::exists(sourceName))
		sourceName = cfg.captureSource;
	if (sourceName.isEmpty())
		return;

	/* An earlier session left another source pointed at its game; that session is over now. */
	if (capturedChange.isValid() && capturedChange.sourceName != sourceName)
		restoreCapture();

	QString title;
	QString error;
	CaptureTarget::Change change;
	if (!CaptureTarget::retarget(sourceName, game.executable, title, error, &change, forceReset)) {
		obs_log(LOG_WARNING, "could not point capture source at %s: %s", utf8(game.executable).constData(),
			utf8(error).constData());
		return;
	}

	/* Same source still pointed at an earlier game: keep its original settings to go back to. */
	if (capturedChange.isValid())
		capturedChange.applied = change.applied;
	else
		capturedChange = change;
	captureOwner = game.executable.toLower();
	saveConfig();

	captureWaitClock.restart();
	captureRetries = 0;
	captureHooked = false;
	captureHadWindow = !title.isEmpty();
	captureWatchStopped = false;

	if (title.isEmpty())
		obs_log(LOG_INFO, "'%s' now captures %s (window not open yet; it will be picked up when it appears)",
			utf8(sourceName).constData(), utf8(game.executable).constData());
	else
		obs_log(LOG_INFO, "'%s' now captures %s window '%s'", utf8(sourceName).constData(),
			utf8(game.executable).constData(), utf8(title).constData());
}

/*
 * A capture source pointed at a game doesn't always manage to capture it: Game Capture can fail
 * to hook a game that is still starting up and keep failing, which records a blank screen. While
 * a game is recorded, check that its source is capturing. If the game has a window open but the
 * source hasn't captured it for a while, point the source at the window again, which makes OBS
 * start over. Also point it again once the window opens if it wasn't open at the start.
 */
void AutoRecorder::watchCapture()
{
	if (!capturedChange.isValid() || captureWatchStopped || captureOwner != activeGame.toLower() ||
	    (phase != Phase::Recording && phase != Phase::Stopping))
		return;

	const QByteArray source = utf8(capturedChange.sourceName);
	const QByteArray game = utf8(activeGame);
	const CaptureTarget::HookState state = CaptureTarget::hookState(capturedChange.sourceName);
	if (!state.exists)
		return;

	if (state.hooked) {
		if (!captureHooked)
			obs_log(LOG_INFO, "'%s' is capturing %s", source.constData(), game.constData());
		captureHooked = true;
		captureRetries = 0;
		captureWaitClock.restart();
		return;
	}
	if (captureHooked) {
		captureHooked = false;
		captureWaitClock.restart();
		obs_log(LOG_INFO, "'%s' stopped capturing %s", source.constData(), game.constData());
	}

	/* A source that isn't in the live scene doesn't try to capture, and a game without a
	   window has nothing to capture; neither is a failure. */
	QString windowTitle;
	if (!state.showing || !CaptureTarget::findGameWindow(activeGame, windowTitle)) {
		captureWaitClock.restart();
		return;
	}

	/* Someone set the source up by hand during the session; leave it to them. */
	if (!CaptureTarget::stillApplied(capturedChange)) {
		captureWatchStopped = true;
		obs_log(LOG_INFO, "'%s' was edited during the session; no longer checking that it captures %s",
			source.constData(), game.constData());
		return;
	}

	const GameEntry *entry = nullptr;
	for (const GameEntry &candidate : cfg.games) {
		if (candidate.executable.compare(activeGame, Qt::CaseInsensitive) == 0)
			entry = &candidate;
	}
	if (!entry)
		return;

	if (!captureHadWindow) {
		obs_log(LOG_INFO, "%s opened its window; pointing '%s' at it", game.constData(), source.constData());
		pointCaptureAtGame(*entry);
		return;
	}

	const qint64 wait = std::min(kCaptureWaitMs << std::min(captureRetries, 2), kMaxCaptureWaitMs);
	if (captureWaitClock.elapsed() + kTickSlackMs < wait)
		return;

	const int retries = captureRetries + 1;
	obs_log(LOG_WARNING, "'%s' has not captured %s for %lld s; pointing it at the game's window again (try %d)",
		source.constData(), game.constData(), static_cast<long long>((captureWaitClock.elapsed() + 500) / 1000),
		retries);
	pointCaptureAtGame(*entry, true);
	captureRetries = retries;
}

void AutoRecorder::restoreCapture()
{
	if (!capturedChange.isValid())
		return;

	const CaptureTarget::Change change = capturedChange;
	capturedChange = CaptureTarget::Change();
	captureOwner.clear();

	const QByteArray name = utf8(change.sourceName);
	switch (CaptureTarget::restore(change)) {
	case CaptureTarget::RestoreResult::Restored:
		obs_log(LOG_INFO, "'%s' is back to its own capture settings", name.constData());
		break;
	case CaptureTarget::RestoreResult::SourceGone:
		obs_log(LOG_INFO, "'%s' no longer exists; nothing to put back", name.constData());
		break;
	case CaptureTarget::RestoreResult::ChangedByUser:
		obs_log(LOG_INFO, "'%s' was edited during the session; leaving its settings as they are",
			name.constData());
		break;
	}
	saveConfig();
}

void AutoRecorder::beginRecording(const GameEntry &game)
{
	switchToGameScene(game);
	pointCaptureAtGame(game);

	outputDir.clear();
	if (!game.subfolder.trimmed().isEmpty()) {
		QString error;
		if (!pathOverride.apply(game.subfolder, outputDir, error)) {
			obs_log(LOG_WARNING, "not using subfolder '%s' for %s: %s", utf8(game.subfolder).constData(),
				utf8(game.executable).constData(), utf8(error).constData());
			outputDir.clear();
		}
	}
	if (outputDir.isEmpty())
		outputDir = RecordingPathOverride::baseDirectory();

	phase = Phase::Starting;
	activeGame = game.executable;
	phaseClock.restart();

	obs_log(LOG_INFO, "starting recording for %s into '%s'", utf8(activeGame).constData(),
		utf8(QDir::toNativeSeparators(outputDir)).constData());
	obs_frontend_recording_start();
}

void AutoRecorder::endRecording()
{
	phase = Phase::StopRequested;
	phaseClock.restart();
	obs_log(LOG_INFO, "stopping recording for %s", utf8(activeGame).constData());
	obs_frontend_recording_stop();
}

void AutoRecorder::handleFrontendEvent(enum obs_frontend_event event)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
		/* OBS has read the path by now, so the user's setting can go back. */
		pathOverride.restore();
		if (phase == Phase::Starting) {
			phase = Phase::Recording;
			recordingClock.start();
		}
		emit statusChanged();
		break;

	case OBS_FRONTEND_EVENT_RECORDING_STOPPED: {
		pathOverride.restore();
		const bool closedGame = phase == Phase::StopRequested;
		if (phase == Phase::Starting || phase == Phase::Recording || phase == Phase::Stopping) {
			/* Stopped by the user (or by an error) while the game is still open:
			   don't start again until the game is closed and relaunched. */
			suppressedGame = activeGame.toLower();
			obs_log(LOG_INFO,
				"recording for %s was stopped outside Autopilot; waiting for the game to close",
				utf8(activeGame).constData());
		}
		if (phase != Phase::Idle && phase != Phase::Pending)
			resetToIdle();
		/* The game is gone, so its session is over. If it was stopped by hand, the
		   scene stays until the game closes (handled in tick()). */
		if (closedGame) {
			returnToPreviousScene();
			restoreCapture();
		}
		emit statusChanged();
		break;
	}

	case OBS_FRONTEND_EVENT_PROFILE_CHANGING:
		/* Never let the override leak into another profile. */
		pathOverride.restore();
		break;

	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
		/* OBS saves the old collection right after this, so put the source back first. */
		restoreCapture();
		/* Scene names from one collection mean nothing in the next. */
		previousScene.clear();
		gameScene.clear();
		sceneOwner.clear();
		break;

	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		sourcesChangedTimer.start();
		break;

	default:
		break;
	}
}

AutoRecorder::Status AutoRecorder::status() const
{
	Status s;
	s.phase = phase;
	s.automationEnabled = cfg.automationEnabled;
	s.game = activeGame;
	s.outputDir = outputDir;
	s.manualRecording = phase == Phase::Idle && obs_frontend_recording_active();
	if (phase == Phase::Pending || phase == Phase::Stopping)
		s.secondsRemaining = remainingSeconds(countdownDelay);
	if (recordingClock.isValid())
		s.recordingSeconds = recordingClock.elapsed() / 1000;

	s.games.reserve(cfg.games.size());
	for (const GameEntry &game : cfg.games)
		s.games.append({game.executable, lastRunning.contains(game.executable.toLower())});
	return s;
}
