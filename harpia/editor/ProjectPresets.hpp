#pragma once

#include "timeline/SoundPresets.hpp"

#include <QMap>
#include <QSize>

namespace harpia {

struct ProjectPreset {
	QSize canvas{1920, 1080};
	double fps = 0.0;
	QColor background = Qt::black;
	TlProjectDefaults defaults;
	QVector<TlTrack> tracks;
	QJsonObject tagsAndSounds;
	TlSparkSettings spark;
	int originalVolume = 100;
	bool duckOriginal = false;
};

namespace project_presets {

inline constexpr int kMaxCanvasSide = 7680;

ProjectPreset captureTimeline(const TimelineModel &model, const std::function<SoundRef(int)> &soundFor);

struct AppliedTimeline {
	QVector<int> existingLanes;
	PresetMergeResult sounds;
};

// Track names and kinds match existing lanes. Additional lanes are added
// within their group so existing clips keep their compositing order.
AppliedTimeline applyTimeline(TimelineModel &model, const ProjectPreset &preset,
			      const std::function<int(const SoundRef &)> &sourceFor);

QMap<QString, ProjectPreset> load(QString *error = nullptr);
bool save(const QString &name, const ProjectPreset &preset, bool replace, QString &error);

} // namespace project_presets
} // namespace harpia
