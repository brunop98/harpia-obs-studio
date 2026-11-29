// Undo in the real editor window, through the real Ctrl+Z / Ctrl+Y shortcuts.
//
//   * A change of selection is an undo step: click a clip, click another,
//     Ctrl+Z goes back to the first, again to nothing, Ctrl+Y forward.
//   * A selection box is ONE step, however many clips it swept past on the way.
//   * Force ripple (track menu) closes a track's gaps as one step that
//     Ctrl+Z puts back exactly.
//   * Dragging a group moves every member, and Ctrl+Z puts every member and
//     the selection back.
//   * An Inspector-style edit (nudge, through clipsChanged) is undoable too.
#include "editor/VideoEditorWindow.hpp"
#include "editor/timeline/TimelineView.hpp"
#include "support/ContextMenu.hpp"

#include <QApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMouseEvent>
#include <QPushButton>
#include <QShortcut>
#include <QThread>
#include <QTimer>

#include <cstdio>

using namespace harpia;

static int failures = 0;
static void ok(bool c, const char *w)
{
	std::printf("  %s %s\n", c ? "PASS" : "FAIL", w);
	if (!c)
		++failures;
}

static void settle(int ms)
{
	QElapsedTimer t;
	t.start();
	while (t.elapsed() < ms) {
		QApplication::processEvents();
		QThread::msleep(5);
	}
}

static void mouse(QWidget *w, QEvent::Type t, QPoint p, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
	const Qt::MouseButtons held = t == QEvent::MouseButtonRelease ? Qt::NoButton : Qt::MouseButtons(Qt::LeftButton);
	QMouseEvent e(t, QPointF(p), w->mapToGlobal(QPointF(p)), t == QEvent::MouseMove ? Qt::NoButton : Qt::LeftButton,
		      held, mods);
	QApplication::sendEvent(w, &e);
}

static void click(QWidget *w, QPoint p, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
	mouse(w, QEvent::MouseButtonPress, p, mods);
	mouse(w, QEvent::MouseButtonRelease, p, mods);
	settle(30);
}

static void sideClick(QWidget *widget, Qt::MouseButton button)
{
	const QPointF at(widget->rect().center());
	QMouseEvent press(QEvent::MouseButtonPress, at, widget->mapToGlobal(at), button, button, Qt::NoModifier);
	QApplication::sendEvent(widget, &press);
	QMouseEvent release(QEvent::MouseButtonRelease, at, widget->mapToGlobal(at), button, Qt::NoButton, Qt::NoModifier);
	QApplication::sendEvent(widget, &release);
	settle(30);
}

static void drag(QWidget *w, QPoint from, QPoint to, Qt::KeyboardModifiers mods = Qt::NoModifier)
{
	mouse(w, QEvent::MouseButtonPress, from, mods);
	for (int k = 1; k <= 4; ++k)
		mouse(w, QEvent::MouseMove, from + (to - from) * k / 4, mods);
	mouse(w, QEvent::MouseButtonRelease, to, mods);
	settle(30);
}

// The live shortcut bound to `key`, as the registry built it.
static QShortcut *shortcutFor(QWidget &w, const QKeySequence &key)
{
	for (QShortcut *s : w.findChildren<QShortcut *>())
		if (s->key() == key && s->isEnabled())
			return s;
	return nullptr;
}

static QVector<qint64> starts(const TimelineView *tv, int track)
{
	QVector<qint64> out;
	for (const TlClip &c : tv->model().tracks[track].clips)
		out.push_back(c.outStartMs);
	return out;
}

int main(int argc, char **argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	QApplication app(argc, argv);
	const QString media = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral(".");
	const QString video = media + QStringLiteral("/av_red.mp4");
	if (!QFile::exists(video)) {
		std::printf("missing %s\n", qPrintable(video));
		return 2;
	}

	VideoEditorWindow w(video);
	w.resize(1400, 900);
	w.show();
	settle(300);
	for (QPushButton *b : w.findChildren<QPushButton *>())
		if (b->text() == QStringLiteral("Full Editing")) {
			b->click();
			settle(300);
			break;
		}
	TimelineView *tv = w.findChild<TimelineView *>();
	ok(tv != nullptr, "in Full editing");
	if (!tv)
		return 1;
	int src = -1;
	for (const TlTrack &t : tv->model().tracks)
		for (const TlClip &c : t.clips)
			src = c.sourceId;
	ok(src >= 0, "the video is on the timeline");

	QShortcut *undoKey = shortcutFor(w, QKeySequence(Qt::CTRL | Qt::Key_Z));
	QShortcut *redoKey = shortcutFor(w, QKeySequence(Qt::CTRL | Qt::Key_Y));
	if (!redoKey)
		redoKey = shortcutFor(w, QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_Z));
	ok(undoKey && redoKey, "Ctrl+Z and Ctrl+Y are bound");
	if (!undoKey || !redoKey)
		return 1;
	const auto undo = [&]() {
		emit undoKey->activated();
		settle(60);
	};
	const auto redo = [&]() {
		emit redoKey->activated();
		settle(60);
	};

	// One video track, three one-second clips with gaps between them.
	TimelineModel m;
	TlTrack t;
	t.kind = TlTrack::Kind::Video;
	for (qint64 at : {0, 2000, 5000}) {
		TlClip c;
		c.type = TlClip::Type::Video;
		c.sourceId = src;
		c.srcStartMs = 0;
		c.srcEndMs = 1000;
		c.outStartMs = at;
		t.clips.append(c);
	}
	m.tracks = {t};
	tv->setModelAndCommit(m);
	settle(400);
	tv->zoomToFit();
	settle(50);

	const auto centre = [&](int ci) { return tv->clipRectForTest(0, ci).center(); };

	std::printf("\n-- selection is an undo step --\n");
	{
		// Start from nothing selected (a clip selected before the model was
		// swapped in stays selected), which is itself one step.
		tv->setSelectionState(TlSelection());
		settle(60);
		ok(tv->selectedCountForTest() == 0, "nothing selected to begin with");
		click(tv, centre(0));
		ok(tv->selectedClip() == 0 && tv->selectedCountForTest() == 1, "clicked clip 1");
		click(tv, centre(2));
		ok(tv->selectedClip() == 2, "clicked clip 3");
		undo();
		ok(tv->selectedClip() == 0 && tv->selectedCountForTest() == 1, "Ctrl+Z: back to clip 1");
		undo();
		ok(tv->selectedCountForTest() == 0, "Ctrl+Z again: nothing selected");
		redo();
		ok(tv->selectedClip() == 0, "Ctrl+Y: clip 1 again");
		redo();
		ok(tv->selectedClip() == 2, "Ctrl+Y: clip 3 again");
	}

	std::printf("\n-- a selection box is one step --\n");
	{
		click(tv, centre(1));
		const QRect r0 = tv->clipRectForTest(0, 0), r2 = tv->clipRectForTest(0, 2);
		drag(tv, QPoint(r0.left() + 2, r0.top() + 2), QPoint(r2.right() - 2, r0.top() + 5), Qt::ShiftModifier);
		ok(tv->selectedCountForTest() == 3, "the box took all three");
		undo();
		ok(tv->selectedClip() == 1 && tv->selectedCountForTest() == 1,
		   "one Ctrl+Z goes straight back to the clip before the box");
		redo();
		ok(tv->selectedCountForTest() == 3, "Ctrl+Y: the box's three again");
	}

	std::printf("\n-- dragging the group, undone as one --\n");
	{
		const QVector<qint64> before = starts(tv, 0);
		const QPoint grab = centre(1); // not the primary
		drag(tv, grab, grab + QPoint(80, 0));
		const QVector<qint64> after = starts(tv, 0);
		const qint64 d = after[1] - before[1];
		std::printf("     moved by %lld ms\n", (long long)d);
		ok(d > 0 && after[0] - before[0] == d && after[2] - before[2] == d, "all three moved together");
		ok(tv->selectedCountForTest() == 3, "still all selected");
		undo();
		ok(starts(tv, 0) == before, "Ctrl+Z: every clip back where it was");
		ok(tv->selectedCountForTest() == 3, "with the group still selected");
		redo();
		ok(starts(tv, 0) == after, "Ctrl+Y: moved again");
		undo();
	}

	std::printf("\n-- force ripple --\n");
	{
		const QVector<qint64> before = starts(tv, 0);
		const int moved = tv->forceRipple(0);
		settle(60);
		const QVector<qint64> after = starts(tv, 0);
		std::printf("     starts %lld %lld %lld -> %lld %lld %lld\n", (long long)before[0], (long long)before[1],
			    (long long)before[2], (long long)after[0], (long long)after[1], (long long)after[2]);
		ok(moved == 2, "two clips moved");
		ok(after[0] == before[0] && after[1] == before[0] + 1000 && after[2] == before[0] + 2000,
		   "back to back, the first where it was");
		ok(tv->forceRipple(0) == 0, "a second time: nothing to do");
		undo();
		ok(starts(tv, 0) == before, "Ctrl+Z: the gaps are back");
		redo();
		ok(starts(tv, 0) == after, "Ctrl+Y: closed again");
	}

	std::printf("\n-- an edit through clipsChanged (nudge) --\n");
	{
		click(tv, centre(2));
		const QVector<qint64> before = starts(tv, 0);
		tv->nudgeSelection(500);
		settle(500); // past the coalescing timer
		ok(starts(tv, 0)[2] == before[2] + 500, "nudged");
		undo();
		ok(starts(tv, 0) == before, "Ctrl+Z puts it back");
	}

	std::printf("\n-- a paste and the selection it makes are one step --\n");
	{
		// One clip: a plain click on a member of a group keeps the group
		// (that is what lets a group be dragged), so clear it first.
		tv->setSelectionState(TlSelection());
		settle(60);
		click(tv, centre(0));
		ok(tv->selectedCountForTest() == 1, "one clip selected to copy");
		const int clipsBefore = tv->model().tracks[0].clips.size();
		const auto entries = tv->copySelection();
		tv->pasteAt(entries, 9000);
		settle(60);
		std::printf("     after paste: %d tracks, track 0 has %d clips, selected %d/%d (%d in all)\n",
			    int(tv->model().tracks.size()), int(tv->model().tracks[0].clips.size()), tv->selectedTrack(),
			    tv->selectedClip(), tv->selectedCountForTest());
		ok(tv->model().tracks[0].clips.size() == clipsBefore + 1, "pasted");
		ok(tv->selectedClip() == clipsBefore, "the pasted clip is selected");
		undo();
		std::printf("     after undo: %d tracks, track 0 has %d clips, selected %d/%d (%d in all)\n",
			    int(tv->model().tracks.size()), int(tv->model().tracks[0].clips.size()), tv->selectedTrack(),
			    tv->selectedClip(), tv->selectedCountForTest());
		ok(tv->model().tracks[0].clips.size() == clipsBefore, "one Ctrl+Z removes the paste");
		ok(tv->selectedClip() == 0 && tv->selectedCountForTest() == 1, "and brings back what was selected");
	}

	std::printf("\n-- setting every selected video's duration is one undo step --\n");
	{
		tv->setModelAndCommit(m);
		tv->selectClip(0, 0);
		tv->addToSelection(0, 1);
		tv->addToSelection(0, 2);
		settle(60);
		const TimelineModel before = tv->model();
		ok(tv->trimSelectedVideosToDuration(500) == 3, "all three videos were trimmed to half a second");
		settle(60);
		const TimelineModel trimmed = tv->model();
		undo();
		ok(tv->model() == before, "one Ctrl+Z restores every duration and original start time");
		ok(tv->selectedCountForTest() == 3, "and keeps the whole selection");
		redo();
		ok(tv->model() == trimmed, "one Ctrl+Y reapplies the complete batch trim");
		w.activateWindow();
		settle(30);
		sideClick(tv, Qt::BackButton);
		ok(tv->model() == before && tv->selectedCountForTest() == 3,
		   "one mouse Back click restores the batch trim and its complete selection");
		sideClick(tv, Qt::ForwardButton);
		ok(tv->model() == trimmed, "one mouse Forward click reapplies the batch trim exactly once");
	}

	std::printf("\n-- global Delete removes a selected track as one undoable edit --\n");
	{
		TimelineModel lanes;
		TlTrack remove = m.tracks[0], keep = m.tracks[0], empty;
		remove.name = QStringLiteral("Remove this lane");
		remove.gain = 0.65;
		keep.name = QStringLiteral("Keep this lane");
		keep.kind = TlTrack::Kind::Audio;
		empty.kind = TlTrack::Kind::Effect;
		empty.name = QStringLiteral("Empty authored FX");
		lanes.tracks = {remove, empty, keep};
		tv->setModelAndCommit(lanes);
		settle(60);
		const auto header = [tv](int track) {
			const QRect lock = tv->headerToggleRectForTest(track, 0);
			return QPoint(lock.left() - 4, lock.center().y());
		};
		QShortcut *removeKey = shortcutFor(w, QKeySequence(Qt::Key_Delete));
		QShortcut *backspace = shortcutFor(w, QKeySequence(Qt::Key_Backspace));
		ok(removeKey && backspace, "the window owns Delete and Backspace shortcuts");
		if (removeKey && backspace) {
			click(tv, header(0));
			ok(tv->selectedHeaderTrack() == 0 && !tv->hasSelection(), "a header is selected while no clips are selected");
			emit removeKey->activated();
			settle(60);
			const TimelineModel deleted = tv->model();
			ok(deleted.tracks.size() == 2 && deleted.tracks[0].name == empty.name && deleted.tracks[1].name == keep.name,
			   "the real global Delete route removes the selected lane and every clip on it");
			emit removeKey->activated();
			emit backspace->activated();
			settle(30);
			ok(tv->model() == deleted && tv->selectedHeaderTrack() == -1,
			   "repeated global Delete cannot accidentally take the next lane");
			undo();
			ok(tv->model() == lanes, "one Ctrl+Z restores the complete track, clips, settings and lane order");
			redo();
			ok(tv->model() == deleted, "one Ctrl+Y deletes the whole track again");
			click(tv, header(0)); // the empty effect lane is now first
			emit backspace->activated();
			settle(60);
			ok(tv->trackCount() == 1 && tv->model().tracks[0].name == keep.name,
			   "global Backspace also removes an empty selected track");
			undo();
			ok(tv->model() == deleted, "one undo brings an empty authored track back");
			click(tv, header(0));
			QLineEdit typing(&w);
			typing.setText(QStringLiteral("abcd"));
			typing.show();
			w.activateWindow();
			typing.setFocus();
			typing.setCursorPosition(1);
			settle(30);
			emit removeKey->activated(); // exercise the router's typing safety too
			ok(tv->model() == deleted, "the global Delete callback cannot remove a selected track while a text field has focus");
			QKeyEvent key(QEvent::KeyPress, Qt::Key_Delete, Qt::NoModifier);
			QApplication::sendEvent(&typing, &key);
			ok(typing.text() == QStringLiteral("acd") && tv->model() == deleted,
			   "Delete edits the focused text and leaves the track intact");
		}
	}

	std::printf("\n-- persistent groups and individual selection survive undo --\n");
	{
		tv->setModelAndCommit(m); settle(100);
		tv->selectClip(0, 0); tv->addToSelection(0, 1); settle(100);
		QShortcut *group = shortcutFor(w, QKeySequence(Qt::Key_G));
		ok(group && group->isEnabled(), "G is available through shortcut registry in Full Editing");
		if (group) {
			tv->setFocus(); emit group->activated(); settle(100);
			const TimelineModel grouped = tv->model();
			ok(grouped.tracks[0].clips[0].group != 0 && grouped.tracks[0].clips[0].group == grouped.tracks[0].clips[1].group,
			   "G creates a persistent group");
			undo(); ok(tv->model() == m, "Undo restores pre-group model");
			redo(); ok(tv->model() == grouped, "Redo restores persistent membership");
			QLineEdit text(&w); text.show(); text.setFocus(); settle(30);
			emit group->activated();
			ok(tv->model() == grouped, "group command cannot edit timeline while typing in text field");
			QKeyEvent g(QEvent::KeyPress, Qt::Key_G, Qt::NoModifier, QStringLiteral("g"));
			QApplication::sendEvent(&text, &g);
			ok(text.text() == QStringLiteral("g"), "typing G remains available in text fields");
			text.hide(); tv->setFocus();
			click(tv, centre(0), Qt::AltModifier); settle(100);
			const TlSelection individual = tv->selectionState();
			ok(individual.individual && tv->selectedPairs().size() == 1, "Alt selects only one persistent member");
			tv->nudgeSelection(100); settle(400);
			undo();
			ok(tv->model() == grouped && tv->selectionState() == individual,
			   "Undo of individual move restores Alt-selection override");
			redo();
			ok(tv->selectionState().individual && tv->selectedPairs().size() == 1,
			   "Redo keeps individual selection");
		}
	}

	std::printf("\n-- force ripple with transitions --\n");
	{
		TimelineModel before = m;
		before.tracks[0].clips[0].outStartMs = 3000;
		before.tracks[0].clips[1].outStartMs = 400;
		before.tracks[0].clips[2].outStartMs = 1100;
		before.tracks.append(m.tracks[0]);
		tv->setModelAndCommit(before);
		TlSelection selection;
		selection.track = 0;
		selection.clip = 2;
		selection.transition = true;
		tv->setSelectionState(selection);
		settle(60);

		QObject menuDriver;
		QTimer::singleShot(0, &menuDriver, [&]() {
			auto *menu = tv->findChild<QMenu *>(QStringLiteral("timelineTrackMenu"));
			if (!menu)
				return;
			auto *ripple = test_menu::openSubmenu(menu, QStringLiteral("Ripple"));
			for (QAction *action : ripple->actions()) {
				if (action->text() != QStringLiteral("Force ripple (remove gaps and transitions)") ||
				    !action->isEnabled())
					continue;
				ripple->setActiveAction(action);
				QKeyEvent enter(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
				QApplication::sendEvent(ripple, &enter);
				break;
			}
			if (menu->isVisible())
				test_menu::dismiss(menu);
		});
		const QPoint at(15, tv->clipRectForTest(0, 1).center().y());
		QMouseEvent right(QEvent::MouseButtonPress, QPointF(at), tv->mapToGlobal(at), Qt::RightButton,
		                  Qt::RightButton, Qt::NoModifier);
		QApplication::sendEvent(tv, &right);
		settle(60);

		TimelineModel packed = before;
		packed.tracks[0].clips[0].outStartMs = 2400;
		packed.tracks[0].clips[2].outStartMs = 1400;
		ok(tv->model() == packed, "the menu closes gaps and overlaps on that video lane, preserving the clips");
		ok(!tv->transitionSelected() && tv->selectedClip() == 2, "the removed transition's incoming clip stays selected");
		ok(tv->forceRipple(0, true) == 0, "running it again has nothing to do");
		undo();
		ok(tv->model() == before && tv->selectionState() == selection, "one Ctrl+Z restores the gap and transition");
		redo();
		ok(tv->model() == packed && !tv->transitionSelected(), "one Ctrl+Y reapplies the whole edit");
	}

	std::printf("\n%s\n", failures ? "FAILURES" : "ALL PASSED (0 failures)");
	return failures ? 1 : 0;
}
