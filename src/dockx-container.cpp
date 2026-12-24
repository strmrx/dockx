/*
DockX for OBS Studio (by StrmrX) -- second-monitor managed dock container.
One DockX-owned window (dock nesting on) that lives on another screen. Panels
assigned to it are reparented in and can be nested, tabbed and split freely,
exactly like OBS's own main window -- so you finally get a full-height chat
column plus a stacked column beside it, on your second monitor, as ONE tidy
managed surface instead of a pile of floating docks.

Everything the container holds, the way it is arranged, and the screen + size
of the window all restore each launch. The single hard safety rule: on close
(and on OBS exit) every panel is handed back to OBS's main window FIRST, so a
dock can never be stranded off screen or destroyed under OBS.
GPL v2, see plugin-main.cpp for the full notice.
*/

#include "dockx.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>

#include <QCloseEvent>
#include <QDockWidget>
#include <QGuiApplication>
#include <QMainWindow>
#include <QRect>
#include <QScreen>
#include <QWidget>

#include <algorithm>

namespace dockx {
namespace container {

static QMainWindow *mainWindow()
{
	return static_cast<QMainWindow *>(obs_frontend_get_main_window());
}

/* the same stable id the rest of DockX uses: object name, else visible title */
static QString keyOf(const QDockWidget *d)
{
	const QString o = d->objectName();
	return o.isEmpty() ? d->windowTitle() : o;
}

/* forward decls for the window's close handler */
static void captureGeometry();
static void releaseAllHome();

static bool g_shuttingDown = false; /* true only while OBS is exiting */

/* the dialog's refresh hook: fired after every change to the window so the
   Monitors tab lists always show the truth, even when the window is closed
   with its own X button while the dialog sits open */
static std::function<void()> g_onChanged;

static void notifyChanged()
{
	if (g_onChanged && !g_shuttingDown)
		g_onChanged();
}

void setOnChanged(std::function<void()> cb)
{
	g_onChanged = std::move(cb);
}

/* the managed window itself: a plain top-level QMainWindow with dock nesting
   turned on and no menu/central content, so assigned docks fill it entirely */
class ContainerWindow : public QMainWindow {
public:
	ContainerWindow() : QMainWindow(nullptr)
	{
		setObjectName("dockx_container_window");
		setWindowTitle("DockX Panels");
		setAttribute(Qt::WA_DeleteOnClose, false); /* we own the lifetime */
		setAttribute(Qt::WA_QuitOnClose, false);   /* closing it never quits OBS */
		setDockNestingEnabled(true);
		setDockOptions(QMainWindow::AllowNestedDocks | QMainWindow::AllowTabbedDocks |
			       QMainWindow::AnimatedDocks | QMainWindow::GroupedDragging);
		/* a zero-size central widget lets the dock areas own the whole window */
		QWidget *center = new QWidget(this);
		center->setMaximumSize(0, 0);
		setCentralWidget(center);
	}

protected:
	void closeEvent(QCloseEvent *e) override
	{
		if (g_shuttingDown) {
			QMainWindow::closeEvent(e);
			return;
		}
		/* user closed the container: hand the panels back to OBS, forget
		   the assignment, but remember where the window sat so reopening
		   lands in the same place (Joey 2026-09-11: return them home) */
		captureGeometry();
		releaseAllHome();
		State &s = state();
		s.containerOpen = false;
		s.containerDocks.clear();
		s.containerLayout.clear();
		stateSave();
		obs_log(LOG_INFO, "DockX container closed; panels returned to the main window");
		notifyChanged();
		QMainWindow::closeEvent(e);
	}
};

static ContainerWindow *g_win = nullptr;

static QScreen *screenForIndex(int index)
{
	const QList<QScreen *> screens = QGuiApplication::screens();
	if (index >= 0 && index < screens.size())
		return screens[index];
	return QGuiApplication::primaryScreen();
}

/* find a dock by its stable key, wherever it currently lives */
static QDockWidget *findDock(const QString &key)
{
	if (g_win) {
		for (QDockWidget *d : g_win->findChildren<QDockWidget *>())
			if (keyOf(d) == key)
				return d;
	}
	QMainWindow *m = mainWindow();
	if (m) {
		for (QDockWidget *d : m->findChildren<QDockWidget *>())
			if (keyOf(d) == key)
				return d;
	}
	return nullptr;
}

/* size + center a sensible default window on the target screen */
static void centerOnScreen(int screenIndex)
{
	QScreen *scr = screenForIndex(screenIndex);
	if (!g_win || !scr)
		return;
	const QRect a = scr->availableGeometry();
	const int w = a.width() * 2 / 3;
	const int h = a.height() * 4 / 5;
	g_win->resize(w, h);
	g_win->move(a.left() + (a.width() - w) / 2, a.top() + (a.height() - h) / 2);
}

/* the user explicitly picked a monitor: the window MUST end up there, keeping
   its size (clamped to fit) rather than being re-defaulted. A saved position on
   some other screen never overrides a fresh, explicit choice (Joey 2026-12-23:
   "if I click send to second monitor, it should go to the second monitor") */
static void forceToScreen(int screenIndex)
{
	if (!g_win || screenIndex < 0)
		return;
	QScreen *scr = screenForIndex(screenIndex);
	if (!scr)
		return;
	if (QGuiApplication::screenAt(g_win->frameGeometry().center()) == scr)
		return; /* already there */
	const QRect a = scr->availableGeometry();
	const int w = qMin(g_win->width(), a.width());
	const int h = qMin(g_win->height(), a.height());
	g_win->resize(w, h);
	g_win->move(a.left() + (a.width() - w) / 2, a.top() + (a.height() - h) / 2);
}

/* create the window (once) and place it on screen. Uses the saved geometry when
   it still lands on a real screen, else sizes a sensible window on the target */
static void ensureWindow(int screenIndex)
{
	if (!g_win) {
		g_win = new ContainerWindow();

		bool placed = false;
		if (!state().containerGeometry.isEmpty())
			placed = g_win->restoreGeometry(state().containerGeometry);
		if (placed && QGuiApplication::screenAt(g_win->frameGeometry().center()) == nullptr)
			placed = false; /* saved on a monitor that is no longer attached */

		if (!placed)
			centerOnScreen(screenIndex);
	}
	/* always end up visible: the window may already exist but hidden after a
	   user close, and a fresh assign should bring it back onto the screen */
	g_win->show();
	g_win->raise();
}

/* remember the window's position/size + inner arrangement into state */
static void captureGeometry()
{
	if (!g_win)
		return;
	state().containerGeometry = g_win->saveGeometry();
	state().containerLayout = g_win->saveState();
	QScreen *scr = QGuiApplication::screenAt(g_win->frameGeometry().center());
	if (scr)
		state().containerScreen = QGuiApplication::screens().indexOf(scr);
}

/* hand every panel in the container back to the OBS main window (never lost) */
static void releaseAllHome()
{
	QMainWindow *m = mainWindow();
	if (!g_win || !m)
		return;
	int moved = 0;
	for (QDockWidget *d : g_win->findChildren<QDockWidget *>()) {
		m->addDockWidget(Qt::RightDockWidgetArea, d);
		d->setFloating(false);
		d->show();
		moved++;
	}
	if (moved)
		obs_log(LOG_INFO, "DockX container returned %d panel(s) to the main window", moved);
}

bool isOpen()
{
	return g_win != nullptr && g_win->isVisible();
}

void openOn(int screenIndex)
{
	ensureWindow(screenIndex);
	forceToScreen(screenIndex); /* an explicit pick beats any remembered spot */
	g_win->raise();
	g_win->activateWindow(); /* in FRONT, never hiding behind OBS */
	state().containerOpen = true;
	captureGeometry();
	stateSave();
	notifyChanged();
}

void close()
{
	if (g_win)
		g_win->close(); /* runs closeEvent: releases panels + saves */
}

void assign(const QStringList &dockKeys, int screenIndex)
{
	if (dockKeys.isEmpty())
		return;
	ensureWindow(screenIndex);
	forceToScreen(screenIndex); /* an explicit pick beats any remembered spot */
	state().containerOpen = true;

	int added = 0;
	for (const QString &key : dockKeys) {
		QDockWidget *d = findDock(key);
		if (!d)
			continue;
		if (d->parentWidget() == g_win)
			continue; /* already in the container */
		g_win->addDockWidget(Qt::LeftDockWidgetArea, d);
		d->setFloating(false);
		d->show();
		if (!state().containerDocks.contains(key))
			state().containerDocks << key;
		added++;
	}
	g_win->raise();
	g_win->activateWindow();
	captureGeometry();
	stateSave();
	notifyChanged();
	obs_log(LOG_INFO, "DockX container took in %d panel(s)", added);
}

int sendBack(const QStringList &dockKeys)
{
	QMainWindow *m = mainWindow();
	if (!g_win || !m)
		return 0;
	int moved = 0;
	for (const QString &key : dockKeys) {
		QDockWidget *d = nullptr;
		for (QDockWidget *c : g_win->findChildren<QDockWidget *>())
			if (keyOf(c) == key) {
				d = c;
				break;
			}
		if (!d)
			continue;
		m->addDockWidget(Qt::RightDockWidgetArea, d);
		d->setFloating(false);
		d->show();
		state().containerDocks.removeAll(key);
		moved++;
	}
	captureGeometry();
	stateSave();
	notifyChanged();
	if (moved)
		obs_log(LOG_INFO, "DockX container sent %d panel(s) back to the main window", moved);
	return moved;
}

int currentScreen()
{
	if (!isOpen())
		return -1;
	QScreen *scr = QGuiApplication::screenAt(g_win->frameGeometry().center());
	return scr ? (int)QGuiApplication::screens().indexOf(scr) : -1;
}

QList<panels::DockInfo> contained()
{
	QList<panels::DockInfo> out;
	if (!g_win)
		return out;
	for (QDockWidget *d : g_win->findChildren<QDockWidget *>()) {
		if (d->windowTitle().isEmpty())
			continue;
		out.append({keyOf(d), d->windowTitle()});
	}
	std::sort(out.begin(), out.end(), [](const panels::DockInfo &a, const panels::DockInfo &b) {
		return a.title.compare(b.title, Qt::CaseInsensitive) < 0;
	});
	return out;
}

void restoreFromState()
{
	State &s = state();
	if (!s.containerOpen)
		return;
	QMainWindow *m = mainWindow();
	if (!m)
		return;

	ensureWindow(s.containerScreen);

	/* pull the assigned panels in; a key that does not resolve (source gone,
	   or it belongs to a different scene collection) is simply skipped */
	for (const QString &key : s.containerDocks) {
		QDockWidget *d = nullptr;
		for (QDockWidget *c : m->findChildren<QDockWidget *>())
			if (keyOf(c) == key) {
				d = c;
				break;
			}
		if (!d)
			continue;
		g_win->addDockWidget(Qt::LeftDockWidgetArea, d);
		d->setFloating(false);
		d->show();
	}
	/* now restore the nesting arrangement (matched by object name) */
	if (!s.containerLayout.isEmpty())
		g_win->restoreState(s.containerLayout);
	g_win->show();
	g_win->raise();
	obs_log(LOG_INFO, "DockX container reopened on monitor %d", s.containerScreen + 1);
	notifyChanged();
}

Snapshot snapshot()
{
	Snapshot s;
	if (!isOpen())
		return s;
	s.open = true;
	s.geometry = g_win->saveGeometry();
	s.layout = g_win->saveState();
	QScreen *scr = QGuiApplication::screenAt(g_win->frameGeometry().center());
	if (scr)
		s.screen = (int)QGuiApplication::screens().indexOf(scr);
	for (QDockWidget *d : g_win->findChildren<QDockWidget *>())
		s.docks << keyOf(d);
	return s;
}

void applySnapshot(const Snapshot &s)
{
	QMainWindow *m = mainWindow();
	if (!m)
		return;

	if (!s.open) {
		close(); /* closeEvent hands every panel home + clears the assignment */
		return;
	}

	/* the layout wants the window on a screen that is not attached right now:
	   keep every panel in the main window instead of opening a window the user
	   cannot see. The layout itself is untouched; plug the monitor back in and
	   apply it again. */
	const int screenCount = (int)QGuiApplication::screens().size();
	if (s.screen >= screenCount) {
		close();
		obs_log(LOG_INFO,
			"DockX Panels: layout wants monitor %d but only %d attached; panels stay in the main window",
			s.screen + 1, screenCount);
		return;
	}

	/* phase 1: hand home any panel the snapshot does NOT keep in the window.
	   This runs before the caller's main-window restoreState, so those docks
	   are main-window children again when their saved spots are applied */
	if (g_win) {
		QStringList back;
		for (QDockWidget *d : g_win->findChildren<QDockWidget *>())
			if (!s.docks.contains(keyOf(d)))
				back << keyOf(d);
		if (!back.isEmpty())
			sendBack(back);
	}

	/* phase 2: open the window where the snapshot had it. ensureWindow places
	   a NEW window from state().containerGeometry; an existing window keeps
	   its old spot, so move it explicitly afterwards */
	state().containerGeometry = s.geometry;
	ensureWindow(s.screen);
	if (!s.geometry.isEmpty()) {
		g_win->restoreGeometry(s.geometry);
		if (QGuiApplication::screenAt(g_win->frameGeometry().center()) == nullptr)
			centerOnScreen(s.screen); /* saved spot is off every screen now */
	}

	/* phase 3: pull the snapshot's panels in (a key that no longer resolves is
	   simply skipped) and restore their inner arrangement */
	int pulled = 0;
	for (const QString &key : s.docks) {
		QDockWidget *d = findDock(key);
		if (!d)
			continue;
		if (d->parentWidget() != g_win) {
			g_win->addDockWidget(Qt::LeftDockWidgetArea, d);
			d->setFloating(false);
			pulled++;
		}
		d->show();
	}
	if (!s.layout.isEmpty())
		g_win->restoreState(s.layout);
	g_win->show();
	g_win->raise();

	State &st = state();
	st.containerOpen = true;
	st.containerDocks = s.docks;
	captureGeometry();
	stateSave();
	notifyChanged();
	obs_log(LOG_INFO, "DockX Panels: layout opened the window with %d panel(s) (%d pulled in)", (int)s.docks.size(),
		pulled);
}

void shutdown()
{
	/* OBS is exiting: capture the arrangement, then hand every panel back to
	   the main window BEFORE our window dies, so OBS never destroys a dock it
	   still holds a pointer to. containerOpen/containerDocks stay as-is so the
	   container reopens exactly like this next launch. */
	g_shuttingDown = true;
	g_onChanged = nullptr; /* never call into dialog widgets during teardown */
	if (!g_win)
		return;
	captureGeometry();
	releaseAllHome();
	delete g_win;
	g_win = nullptr;
}

} // namespace container
} // namespace dockx
