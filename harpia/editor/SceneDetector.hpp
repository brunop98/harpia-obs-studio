#pragma once

#include <QString>
#include <QVector>

#include <atomic>
#include <functional>

namespace harpia {

// Detects visual scene changes in a video using FFmpeg's scene score
// (libavfilter select='gt(scene,threshold)') within a kept source range.
// Cuts use the same source timestamps as FrameSeeker. Run on a worker thread.
class SceneDetector {
public:
	static QVector<qint64> detect(const QString &path, qint64 fromMs, qint64 toMs, double threshold,
				      std::atomic<bool> *cancel, const std::function<void(int)> &progress,
				      QString *err);
};

} // namespace harpia
