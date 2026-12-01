#include "ProjectPresets.hpp"

#include "timeline/TimelineJson.hpp"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>

#include <numeric>

namespace harpia::project_presets {
namespace {

QString filePath()
{
	const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
	return QDir(dir).filePath(QStringLiteral("harpia/project-presets.json"));
}

bool read(const QString &path, QJsonObject &presets, QString *error)
{
	if (error)
		error->clear();
	QFile file(path);
	if (!file.exists())
		return true;
	if (!file.open(QIODevice::ReadOnly)) {
		if (error)
			*error = file.errorString();
		return false;
	}
	const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
	if (root.value(QStringLiteral("version")).toInt() == 1 && root.value(QStringLiteral("presets")).isObject()) {
		presets = root.value(QStringLiteral("presets")).toObject();
		return true;
	}
	if (error)
		*error = QStringLiteral("The project presets file could not be read.");
	return false;
}

QJsonObject toJson(const ProjectPreset &preset)
{
	TimelineModel model;
	model.backgroundColor = preset.background;
	model.defaults = preset.defaults;
	model.tracks = preset.tracks;
	model.spark = preset.spark;
	QJsonObject o;
	timelineToProject(model, o);
	o.remove(QStringLiteral("harpiaProject"));
	o.insert(QStringLiteral("canvasW"), preset.canvas.width());
	o.insert(QStringLiteral("canvasH"), preset.canvas.height());
	o.insert(QStringLiteral("fps"), preset.fps);
	o.insert(QStringLiteral("tagsAndSounds"), preset.tagsAndSounds);
	o.insert(QStringLiteral("originalVolume"), preset.originalVolume);
	o.insert(QStringLiteral("duckOriginal"), preset.duckOriginal);
	return o;
}

ProjectPreset fromJson(QJsonObject o)
{
	QJsonArray tracks;
	for (const QJsonValue &value : o.value(QStringLiteral("tracks")).toArray()) {
		QJsonObject track = value.toObject();
		track.remove(QStringLiteral("clips"));
		track.remove(QStringLiteral("autoSounds"));
		tracks.append(track);
	}
	o.insert(QStringLiteral("tracks"), tracks);
	const TimelineModel model = timelineFromProject(o);
	ProjectPreset preset;
	preset.canvas = QSize(std::clamp(o.value(QStringLiteral("canvasW")).toInt(1920), 16, kMaxCanvasSide) & ~1,
			      std::clamp(o.value(QStringLiteral("canvasH")).toInt(1080), 16, kMaxCanvasSide) & ~1);
	preset.fps = std::clamp(o.value(QStringLiteral("fps")).toDouble(), 0.0, 240.0);
	preset.background = model.backgroundColor;
	preset.defaults = model.defaults;
	preset.tracks = model.tracks;
	preset.spark = model.spark;
	preset.tagsAndSounds = o.value(QStringLiteral("tagsAndSounds")).toObject();
	preset.originalVolume = std::clamp(o.value(QStringLiteral("originalVolume")).toInt(100), 0, 150);
	preset.duckOriginal = o.value(QStringLiteral("duckOriginal")).toBool();
	return preset;
}

} // namespace

ProjectPreset captureTimeline(const TimelineModel &model, const std::function<SoundRef(int)> &soundFor)
{
	ProjectPreset preset;
	preset.background = model.backgroundColor;
	preset.defaults = model.defaults;
	preset.spark = model.spark;
	QVector<int> lanes(model.tracks.size(), -1);
	for (int i = 0; i < model.tracks.size(); ++i) {
		const TlTrack &source = model.tracks[i];
		if (source.autoSounds)
			continue;
		TlTrack track = source;
		track.clips.clear();
		track.autoLane = false;
		lanes[i] = int(preset.tracks.size());
		preset.tracks.append(track);
	}
	preset.tagsAndSounds = SoundPresets::toJson(model, QString(), soundFor, &lanes);
	return preset;
}

AppliedTimeline applyTimeline(TimelineModel &model, const ProjectPreset &preset,
			      const std::function<int(const SoundRef &)> &sourceFor)
{
	AppliedTimeline result;
	result.existingLanes.resize(model.tracks.size());
	std::iota(result.existingLanes.begin(), result.existingLanes.end(), 0);
	QVector<int> presetLanes;
	for (const TlTrack &track : preset.tracks) {
		int destination = -1;
		for (int i = 0; i < model.tracks.size(); ++i) {
			const TlTrack &existing = model.tracks[i];
			if (!existing.autoSounds && existing.kind == track.kind &&
			    existing.name.compare(track.name, Qt::CaseInsensitive) == 0 && !presetLanes.contains(i)) {
				destination = i;
				break;
			}
		}
		if (destination >= 0) {
			TlTrack &existing = model.tracks[destination];
			if (!existing.locked) {
				TlTrack settings = track;
				settings.clips.swap(existing.clips);
				existing = std::move(settings);
			}
		} else {
			const int sounds = model.soundsLane();
			destination = TimelineModel::isPictureKind(track.kind) ? model.pictureTrackCount()
								      : (sounds >= 0 ? sounds : int(model.tracks.size()));
			model.tracks.insert(destination, track);
			for (QVector<int> *lanes : {&result.existingLanes, &presetLanes})
				for (int &i : *lanes)
					if (i >= destination)
						++i;
		}
		presetLanes.append(destination);
	}
	for (TlSoundRule &rule : model.soundRules)
		rule.lane = result.existingLanes.value(rule.lane, -1);
	model.backgroundColor = preset.background;
	model.defaults = preset.defaults;
	model.spark = preset.spark;
	result.sounds = SoundPresets::merge(model, preset.tagsAndSounds, sourceFor, &presetLanes);
	return result;
}

QMap<QString, ProjectPreset> load(QString *error)
{
	QJsonObject objects;
	if (!read(filePath(), objects, error))
		return {};
	QMap<QString, ProjectPreset> presets;
	for (auto it = objects.constBegin(); it != objects.constEnd(); ++it)
		if (!it.key().trimmed().isEmpty() && it.value().isObject())
			presets.insert(it.key(), fromJson(it.value().toObject()));
	return presets;
}

bool save(const QString &name, const ProjectPreset &preset, bool replace, QString &error)
{
	const QString path = filePath();
	if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
		error = QStringLiteral("Could not create the project presets folder.");
		return false;
	}
	QLockFile lock(path + QStringLiteral(".lock"));
	if (!lock.tryLock(250)) {
		error = QStringLiteral("Project presets are open for writing in another window. Try again.");
		return false;
	}
	QJsonObject presets;
	if (!read(path, presets, &error))
		return false;
	if (!replace && presets.contains(name)) {
		error = QStringLiteral("A preset with that name already exists.");
		return false;
	}
	presets.insert(name, toJson(preset));
	const QByteArray data = QJsonDocument(QJsonObject{{QStringLiteral("version"), 1},
							  {QStringLiteral("presets"), presets}}).toJson(QJsonDocument::Indented);
	QSaveFile file(path);
	if (file.open(QIODevice::WriteOnly) && file.write(data) == data.size() && file.commit())
		return true;
	error = file.errorString();
	return false;
}

} // namespace harpia::project_presets
