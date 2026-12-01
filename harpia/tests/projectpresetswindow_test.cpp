#include "editor/ExportOptionsDialog.hpp"
#include "editor/ProjectPresets.hpp"
#include "editor/VideoEditorWindow.hpp"
#include "editor/subtitles/SubtitleDialog.hpp"

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QFile>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMenu>
#include <QMenuBar>
#include <QPushButton>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>

#include <cstdio>

using namespace harpia;

static int failures;

static void check(bool pass, const char *description)
{
	std::printf("%s %s\n", pass ? "PASS" : "FAIL", description);
	failures += !pass;
}

static QAction *action(VideoEditorWindow &window, const QString &name)
{
	for (QAction *top : window.findChild<QMenuBar *>()->actions())
		if (QMenu *menu = top->menu())
			for (QAction *a : menu->actions())
				if (a->text().section(QLatin1Char('\t'), 0, 0) == name)
					return a;
	return nullptr;
}

static bool choosePreset(QAction *command, const QString &name)
{
	if (!command)
		return false;
	bool used = false;
	QTimer choose;
	QObject::connect(&choose, &QTimer::timeout, &choose, [&]() {
		auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
		if (!dialog)
			return;
		auto *picker = dialog->findChild<QComboBox *>(QStringLiteral("projectPresetPicker"));
		auto *apply = dialog->findChild<QPushButton *>(QStringLiteral("applyProjectPreset"));
		if (!picker || !apply)
			return;
		choose.stop();
		const int index = picker->findData(name);
		if (index < 0) {
			dialog->reject();
			return;
		}
		picker->setCurrentIndex(index);
		emit picker->activated(index);
		used = true;
		apply->click();
	});
	QTimer timeout;
	timeout.setSingleShot(true);
	QObject::connect(&timeout, &QTimer::timeout, &timeout, []() {
		if (auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
			dialog->reject();
	});
	choose.start(5);
	timeout.start(5000);
	command->trigger();
	return used;
}

static QJsonObject saveProject(VideoEditorWindow &window, const QString &path)
{
	check(window.saveProjectTo(path, true).isEmpty(), "the project saves");
	QFile file(path);
	return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

static void saveCurrentPreset(QAction *command, const QString &name)
{
	if (!command)
		return;
	QTimer::singleShot(0, command, [&]() {
		auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
		if (!dialog)
			return;
		if (auto *save = dialog->findChild<QPushButton *>(QStringLiteral("saveProjectPreset"))) {
			QTimer::singleShot(0, dialog, [&]() {
				if (auto *input = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
					input->setTextValue(name);
					input->accept();
				}
			});
			save->click();
		}
		dialog->reject();
	});
	command->trigger();
}

int main(int argc, char **argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	QApplication app(argc, argv);
	QStandardPaths::setTestModeEnabled(true);
	QCoreApplication::setApplicationName(QUuid::createUuid().toString(QUuid::WithoutBraces));
	QTemporaryDir scratch;
	QSettings::setDefaultFormat(QSettings::IniFormat);
	QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, scratch.path());
	const QString name = QStringLiteral("Channel vertical");
	ProjectPreset preset;
	preset.canvas = QSize(1080, 1920);
	preset.fps = 60;
	preset.background = QColor(QStringLiteral("#112233"));
	preset.defaults.textStyle.emplace().fontPx = 88;
	preset.defaults.subtitleStyle.emplace().fontPx = 48;
	preset.defaults.transition.emplace().type = TransitionType::WipeLeft;
	preset.defaults.transitionMs = 400;
	preset.defaults.exportSettings = QJsonObject{{QStringLiteral("format"), int(ClipExporter::Format::Mkv)},
						     {QStringLiteral("crf"), 19}};
	preset.originalVolume = 60;
	preset.duckOriginal = true;
	TlTrack titles;
	titles.name = QStringLiteral("Titles");
	preset.tracks.append(titles);
	QJsonArray tags{QJsonObject{{QStringLiteral("name"), QStringLiteral("Chapter")},
				   {QStringLiteral("color"), QStringLiteral("#cc3311")}}};
	QJsonArray sounds{QJsonObject{{QStringLiteral("trigger"), int(TlSoundRule::Trigger::Tagged)},
				     {QStringLiteral("tagName"), QStringLiteral("Chapter")},
				     {QStringLiteral("slot"), QStringLiteral("Whoosh")},
				     {QStringLiteral("lane"), 0},
				     {QStringLiteral("volume"), 0.55}}};
	preset.tagsAndSounds = {{QStringLiteral("tags"), tags}, {QStringLiteral("rules"), sounds}};
	QString error;
	check(project_presets::save(name, preset, false, error), "a named project preset saves");
	check(project_presets::load().value(name).defaults == preset.defaults, "defaults round-trip through the preset file");
	check(!project_presets::save(name, preset, false, error), "an existing named preset requires an explicit replace");

	VideoEditorWindow fresh(QString{});
	fresh.show();
	check(choosePreset(fresh.findChild<QAction *>(QStringLiteral("newProjectFromPresetAction")), name),
	      "File can open a new project from a named preset");
	auto *timeline = fresh.findChild<TimelineView *>();
	if (!timeline || timeline->model().tracks.isEmpty())
		return 1;
	check(timeline->model().tags.size() == 1 && timeline->model().soundRules.size() == 1 &&
	      timeline->model().soundRules.first().lane == 0 && timeline->model().tracks.first().name == titles.name,
	      "new project gets named tracks, tags and the sound rule targeting its track");
	QAction *addText = action(fresh, QStringLiteral("Text"));
	check(addText != nullptr, "Add contains Text");
	if (addText)
		addText->trigger();
	check(timeline->selectedClipPtr() && timeline->selectedClipPtr()->text.fontPx == 88,
	      "Add Text uses the project's saved text size");
	TlClip a, b;
	a.type = b.type = TlClip::Type::Text;
	a.srcEndMs = b.srcEndMs = 3000;
	b.outStartMs = 4000;
	TimelineModel twoClips = timeline->model();
	twoClips.tracks[0].clips = {a, b};
	timeline->setModel(twoClips);
	timeline->makeTransitionWithNext(0, 0);
	check(timeline->model().tracks[0].clips[1].transition.type == TransitionType::WipeLeft &&
		      timeline->overlapWith(0, 0, 1) == 400,
	      "an inserted overlap uses the project's transition style and duration");
	const QString copiedName = QStringLiteral("Copy of the channel setup");
	saveCurrentPreset(fresh.findChild<QAction *>(QStringLiteral("projectPresetsAction")), copiedName);
	const auto allPresets = project_presets::load();
	const ProjectPreset copied = allPresets.value(copiedName);
	check(allPresets.contains(copiedName) && copied.defaults == preset.defaults && copied.canvas == preset.canvas &&
		      copied.tracks.size() == 1 && copied.tracks.first().clips.isEmpty() &&
		      copied.tagsAndSounds.value(QStringLiteral("rules")).toArray().size() == 1,
	      "Save preset captures the current setup with no episode clips");

	const QString path = scratch.filePath(QStringLiteral("episode.harpiaproj"));
	const QJsonObject saved = saveProject(fresh, path);
	check(saved.value(QStringLiteral("canvasW")).toInt() == 1080 &&
	      saved.value(QStringLiteral("canvasH")).toInt() == 1920 && saved.value(QStringLiteral("fps")).toInt() == 60,
	      "the project saves its own vertical format");
	VideoEditorWindow reopened(QString{});
	check(reopened.openProjectAt(path), "a saved project can reopen");
	const auto *reopenedTimeline = reopened.findChild<TimelineView *>();
	check(reopenedTimeline && reopenedTimeline->model().defaults == preset.defaults,
	      "the project carries its preset values when reopened");
	if (reopenedTimeline) {
		const auto &rules = reopenedTimeline->model().soundRules;
		check(rules.size() == 1 && rules.first().sourceId > 0 && rules.first().lane == 0 &&
			      QFile::exists(reopened.sourcePathForTest(rules.first().sourceId)),
		      "reopening a project restores the rule's sound and lane even if the sound was the first source");
		ExportOptionsDialog::Context context;
		context.exportSettings = reopenedTimeline->model().defaults.exportSettings;
		context.sourceSize = preset.canvas;
		ExportOptionsDialog exportDialog(context);
		check(exportDialog.format() == ClipExporter::Format::Mkv && exportDialog.videoCrf() == 19,
		      "Export uses the project's format and quality defaults");
		SubtitleDialog subtitleDialog;
		subtitleDialog.setProjectStyle(reopenedTimeline->model().defaults.subtitleStyle);
		check(subtitleDialog.look().style.fontPx == 48, "Subtitles uses the project's font size");
	}

	VideoEditorWindow existing(QString{});
	existing.show();
	auto *existingTimeline = existing.findChild<TimelineView *>();
	TimelineModel original;
	TlTrack footage;
	footage.name = QStringLiteral("Footage");
	b.outStartMs = 2000;
	footage.clips = {a, b};
	original.tracks.append(footage);
	original.markers.append(900);
	existingTimeline->setModelAndCommit(original);
	auto *apply = existing.findChild<QAction *>(QStringLiteral("projectPresetsAction"));
	check(choosePreset(apply, name), "the same preset can be applied to an existing project");
	const auto &merged = existingTimeline->model();
	check(merged.tracks.size() == 2 && merged.tracks.first().clips == footage.clips && merged.markers == original.markers &&
	      merged.defaults == preset.defaults && merged.soundRules.size() == 1 && merged.soundRules.first().lane == 1,
	      "application preserves clips and markers and remaps sound rules to the added lane");
	QAction *undo = action(existing, QStringLiteral("Undo"));
	check(undo && undo->isEnabled(), "applying a preset is undoable");
	if (undo)
		undo->trigger();
	check(existingTimeline->model() == original, "one undo restores the previous setup and timeline");
	const QJsonObject undone = saveProject(existing, scratch.filePath(QStringLiteral("undone.harpiaproj")));
	check(!undone.contains(QStringLiteral("canvasW")), "undo restores the previous auto canvas");
	return failures ? 1 : 0;
}
