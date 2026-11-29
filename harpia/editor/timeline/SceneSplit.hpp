#pragma once

#include "TimelineSlice.hpp"

namespace harpia {

struct SceneSplitPart {
	TlSpan source;
	TlSpan timeline;
};

// Convert FFmpeg's source timestamps to a gapless split of the kept range.
// A cut too close to another boundary is skipped so every part remains usable.
inline QVector<SceneSplitPart> planSceneSplit(const TlClip &clip, QVector<qint64> cuts, qint64 minPartMs)
{
	if (clip.srcStartMs < 0 || clip.srcEndMs <= clip.srcStartMs) {
		return {};
	}
	const double speed = clip.speed > 0.01 ? clip.speed : 1.0;
	const qint64 end = clip.outEndMs();
	std::sort(cuts.begin(), cuts.end());
	QVector<SceneSplitPart> parts;
	qint64 sourceStart = clip.srcStartMs;
	qint64 timelineStart = clip.outStartMs;
	for (qint64 cut : cuts) {
		if (cut <= sourceStart || cut >= clip.srcEndMs) {
			continue;
		}
		const qint64 at = clip.outStartMs + qint64(std::llround((cut - clip.srcStartMs) / speed));
		if (at - timelineStart < minPartMs || end - at < minPartMs) {
			continue;
		}
		parts.append(SceneSplitPart{{sourceStart, cut}, {timelineStart, at}});
		sourceStart = cut;
		timelineStart = at;
	}
	parts.append(SceneSplitPart{{sourceStart, clip.srcEndMs}, {timelineStart, end}});
	return parts;
}

} // namespace harpia
