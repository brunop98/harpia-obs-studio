#pragma once

#include "Component.hpp"

namespace harpia {

inline constexpr auto kKeyPressZoomId = "harpia.keyPressZoom";
inline constexpr auto kZoomScheduleOffset = "scheduleOffsetMs";
inline constexpr auto kZoomScheduleDuration = "scheduleDurationMs";

// A range export can start or end mid-press. Evaluate it at the original
// clip's time so the press count and the phase of each zoom stay the same.
inline void preserveKeyPressZoomTiming(ComponentInstance &component, qint64 head, qint64 duration)
{
	if (component.typeId != QLatin1String(kKeyPressZoomId))
		return;
	const QString offsetKey = QString::fromLatin1(kZoomScheduleOffset);
	const QString durationKey = QString::fromLatin1(kZoomScheduleDuration);
	component.props.insert(offsetKey, component.props.value(offsetKey).toLongLong() + head);
	if (component.props.value(durationKey).toLongLong() <= 0)
		component.props.insert(durationKey, duration);
}

inline void restoreKeyPressZoomTiming(const ComponentInstance &component, EvalContext &context)
{
	if (component.typeId != QLatin1String(kKeyPressZoomId))
		return;
	const qint64 duration = component.props.value(QString::fromLatin1(kZoomScheduleDuration)).toLongLong();
	if (duration > 0) {
		context.tMs += component.props.value(QString::fromLatin1(kZoomScheduleOffset)).toLongLong();
		context.durMs = duration;
	}
}

} // namespace harpia
