#pragma once

// Data model for the "Full editing" multi-track timeline (an NLE-style stacked
// set of video + audio tracks). Unlike the sequential Multi-Cut model
// (CutSegment), every clip here carries an EXPLICIT output position
// (outStartMs), so clips can sit anywhere with gaps, and video tracks stack and
// composite (top track over lower ones).
//
// GL-free and libav-free so the widget, the compositor, the window, and the
// exporter can all share it.

#include "RichText.hpp"
#include "../FadeCurve.hpp"
#include "../component/Component.hpp"

#include <functional>
#include "Ease.hpp"
#include "PathCurve.hpp"
#include "TlTransform.hpp"
#include "EffectClip.hpp"
#include "Transitions.hpp"
#include "Spotlight.hpp"

#include <QColor>
#include <QHash>
#include <QJsonObject>
#include <QMap>
#include <QRect>
#include <QString>
#include <QStringList>
#include <QVector>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <optional>

namespace harpia {

// One animation keyframe: a pose pinned to a time inside the clip. `tMs` is an
// offset from the clip's outStartMs, in OUTPUT time. `ease` shapes the curve
// from this keyframe to the next.
// One channel's presence at a keyframe. A key does not have to pin every
// channel: the Position tab can hold a key at 1s that Scale knows nothing
// about, and each channel interpolates only across the keys that carry it.
struct TlKeyChannel {
	bool on = true;
	TlEase ease = TlEase::EaseInOut;
	double bez1 = 0.42, bez2 = 0.58; // Bezier handles (TlEase::Bezier only)

	bool operator==(const TlKeyChannel &o) const
	{
		return on == o.on && ease == o.ease && bez1 == o.bez1 && bez2 == o.bez2;
	}
};

struct TlKeyframe {
	qint64 tMs = 0;
	TlTransform tf;
	// Which channels this key pins, and how each leaves it. Defaulting all four
	// to on keeps a key created the old way (one pose, one ease) behaving
	// exactly as it did.
	TlKeyChannel pos, scale, rot, opacity;

	// The motion PATH leaving this key, to the next key that pins position:
	// straight (the default, and every key made before this existed) or a
	// curve (PathCurve.hpp). The handles are offsets from this key's position,
	// in canvas fractions; while `handlesManual` is off they are worked out
	// from the neighbouring keys (a smooth curve) and the stored values are
	// ignored. `handlesBroken`: in and out move independently (Alt-drag)
	// instead of mirroring each other.
	bool curvedPath = false;
	bool handlesManual = false;
	bool handlesBroken = false;
	double inX = 0.0, inY = 0.0, outX = 0.0, outY = 0.0;

	// The channel record for a lane index (0 = position, 1 = scale, 2 = rotation,
	// 3 = opacity), so the editor can drive all four through one code path.
	TlKeyChannel &channel(int lane)
	{
		switch (lane) {
		case 1: return scale;
		case 2: return rot;
		case 3: return opacity;
		default: return pos;
		}
	}
	const TlKeyChannel &channel(int lane) const
	{
		return const_cast<TlKeyframe *>(this)->channel(lane);
	}

	bool operator==(const TlKeyframe &o) const
	{
		return tMs == o.tMs && tf.posX == o.tf.posX && tf.posY == o.tf.posY &&
		       tf.scale == o.tf.scale && tf.rotation == o.tf.rotation &&
		       tf.opacity == o.tf.opacity && pos == o.pos && scale == o.scale &&
		       rot == o.rot && opacity == o.opacity && curvedPath == o.curvedPath &&
		       handlesManual == o.handlesManual && handlesBroken == o.handlesBroken && inX == o.inX &&
		       inY == o.inY && outX == o.outX && outY == o.outY;
	}
};

// The animatable channels, in the order the keyframe editor shows them.
enum TlLane { TlLanePos = 0, TlLaneScale = 1, TlLaneRot = 2, TlLaneOpacity = 3 };
inline constexpr int kTlLaneCount = 4;
inline const char *tlLaneName(int lane)
{
	switch (lane) {
	case TlLaneScale: return "Scale";
	case TlLaneRot: return "Rotation";
	case TlLaneOpacity: return "Opacity";
	default: return "Position";
	}
}

// Styling for a text clip. Rendered by TimelineCompositor with QPainter, so the
// preview and the exported frames use identical text.
enum TlTextBoxShape { TlTextBoxRectangle = 0, TlTextBoxFitText = 1 };
enum TlTextVerticalAlign { TlTextAlignManual = 0, TlTextAlignTop, TlTextAlignMiddle, TlTextAlignBottom };

struct TlText {
	QString text = QStringLiteral("Text");
	QString fontFamily;          // empty = the app's default family
	int fontPx = 64;             // at scale 1.0, relative to a 1080-tall canvas
	bool bold = false;
	bool italic = false;
	QColor color = QColor(0xff, 0xff, 0xff);
	double outlineWidth = 3.0;   // 0 = no outline
	QColor outlineColor = QColor(0x00, 0x00, 0x00);
	// A rectangular background, or a joined sticker following each line's width.
	// Both are re-measured when the text changes, including automatic wrapping.
	//
	// Padding and radius are in the SAME reference units as fontPx (relative to
	// a 1080-tall canvas) and are scaled by the same factor when rendering, so
	// the corners and the breathing room track the text size instead of
	// shrinking away on a big canvas.
	bool boxEnabled = false;
	int boxShape = TlTextBoxRectangle; // older projects keep their rectangular background
	QColor boxColor = QColor(0, 0, 0);
	double boxOpacity = 0.6;  // independent of boxColor, so the colour picker
				  // and the transparency don't fight each other
	int boxPadX = 22;         // horizontal breathing room
	int boxPadY = 12;         // vertical
	int boxRadius = 16;       // corner radius; clamped to half the shorter side,
				  // so a large value gives a clean pill
	int align = 1; // 0 = left, 1 = centre, 2 = right (multi-line blocks)
	int verticalAlign = TlTextAlignManual; // placement of the whole block in the video frame
	// Case style, applied when the caption is DRAWN and never to `text` itself.
	// 0 = as typed, 1 = Title Case, 2 = ALL UPPER, 3 = all lower.
	//
	// A style rather than a rewrite, so the words you typed are still the words
	// the clip holds: switching back to "As typed" gives your original casing
	// back, and correcting a typo in an all-caps caption does not mean retyping
	// it in caps. An int, like `align` above, so it serialises and migrates the
	// same way -- an older build reading a newer project gets 0 and draws the
	// text as typed, which is the right thing to do with a style it cannot name.
	int textCase = 0;

	// Alternatives to `text`, one per version of the video (TextVariations.hpp):
	// "I like cats", "I like vultures"... The clip's own text is the first
	// version and is not repeated here. Empty = the clip has no variations.
	// Content, not style: saved with the clip, never with a text preset.
	// Each entry may run over several lines.
	QStringList variations;
	// A "Random text" clip: one of the two kinds of text you can add. Only a
	// random text makes versions -- a plain Text clip's `variations` (if it
	// ever has any) are ignored, so the two kinds never blur together.
	bool random = false;

	bool operator==(const TlText &o) const
	{
		return text == o.text && variations == o.variations && random == o.random && fontFamily == o.fontFamily && fontPx == o.fontPx &&
		       bold == o.bold && italic == o.italic && color == o.color &&
		       outlineWidth == o.outlineWidth && outlineColor == o.outlineColor &&
		       boxEnabled == o.boxEnabled && boxShape == o.boxShape && boxColor == o.boxColor &&
		       boxOpacity == o.boxOpacity && boxPadX == o.boxPadX && boxPadY == o.boxPadY &&
		       boxRadius == o.boxRadius && align == o.align && verticalAlign == o.verticalAlign &&
		       textCase == o.textCase;
	}
};

// The case styles, in the order the Inspector's dropdown lists them.
enum TlTextCase { TlCaseAsTyped = 0, TlCaseTitle = 1, TlCaseUpper = 2, TlCaseLower = 3 };
inline constexpr int kTlTextCaseCount = 4;

// One string, restyled. Kept next to TlText because three places need the same
// answer -- the renderer, the path cache's key and the timeline's clip label --
// and a caption that reads one way on the canvas and another on the strip is
// exactly the kind of drift this file exists to prevent.
inline QString tlApplyTextCase(const QString &s, int textCase)
{
	switch (textCase) {
	case TlCaseUpper:
		return s.toUpper();
	case TlCaseLower:
		return s.toLower();
	case TlCaseTitle: {
		// Lower first, then lift each word's opening letter: "hELLO wORLD"
		// becomes "Hello World" rather than keeping the shouted middles. A
		// "word" starts after any whitespace, so newlines and multiple spaces
		// are handled without splitting and rejoining (which would flatten the
		// line breaks the renderer needs).
		QString out = s.toLower();
		bool atWordStart = true;
		for (int i = 0; i < out.size(); ++i) {
			const QChar ch = out.at(i);
			if (ch.isSpace()) {
				atWordStart = true;
				continue;
			}
			if (atWordStart) {
				out[i] = ch.toUpper();
				atWordStart = false;
			}
		}
		return out;
	}
	default:
		return s;
	}
}

// Slip: the footage window [srcStart, srcEnd) moved through a source `srcTotal`
// long by `wantMs` of SOURCE time, its length unchanged. Returns the part of
// `wantMs` that fits -- never before the source's first frame, never past its
// last -- so a slip that runs out of footage stops at the end instead of
// showing frames that are not there. srcTotal <= 0 means unknown: only the
// footage before the window is known to exist.
inline qint64 tlSlipFit(qint64 srcStart, qint64 srcEnd, qint64 srcTotal, qint64 wantMs)
{
	const qint64 lo = -std::max<qint64>(0, srcStart);
	const qint64 hi = srcTotal > 0 ? std::max<qint64>(0, srcTotal - srcEnd) : 0;
	return std::clamp(wantMs, lo, hi);
}

// What a caption actually draws: its words, with its case style applied.
inline QString tlDisplayText(const TlText &t)
{
	return tlApplyTextCase(t.text, t.textCase);
}

// What a caption says, for a label or a name: cased, and without its rich-text
// tags (<b>, <color=…>), which are how it is drawn rather than what it says.
inline QString tlPlainText(const TlText &t)
{
	return rich_text::plainText(tlDisplayText(t));
}

// One entry in a clip's transform-script stack: which script (file stem in the
// user's scripts folder) and the //@param values it was given.
struct TlScript {
	QString name;
	QMap<QString, double> params;

	bool operator==(const TlScript &o) const { return name == o.name && params == o.params; }
	bool operator!=(const TlScript &o) const { return !(*this == o); }
};

// Rebuild a script stack from list-widget labels of the form "<n>.  <name>",
// where <n> is the entry's ORIGINAL 1-based position. Reordering a list widget
// moves the labels with the rows, so the numbers say where each row came from.
// Returns an empty vector if the labels don't describe a permutation of
// `current` — callers must then leave the stack alone rather than scramble it.
inline QVector<TlScript> reorderScriptsByLabel(const QStringList &labels,
					       const QVector<TlScript> &current)
{
	if (labels.size() != current.size())
		return {};
	QVector<TlScript> out;
	out.reserve(current.size());
	QVector<bool> used(current.size(), false);
	for (const QString &label : labels) {
		bool ok = false;
		const int from = label.section(QLatin1Char('.'), 0, 0).trimmed().toInt(&ok) - 1;
		if (!ok || from < 0 || from >= current.size() || used[from])
			return {}; // unparseable, out of range, or a duplicate
		used[from] = true;
		out.append(current[from]);
	}
	return out;
}

// One clip placed on a track. Video and Text clips use the transform/keyframes;
// audio clips use volume/fades (+ cached peaks for the waveform). `sourceId`
// refers to an EditorSource in the window's media pool (unused for Text).
// TlClip::soundRule on a clip placed by a Sound component rather than a rule.
inline constexpr int kSoundFromComponent = -1;

// One footage choice of a Random clip: its file, source start and position offset.
// Its length is the clip's own, so every choice fills exactly the same slot.
struct TlClipOption {
	int sourceId = 0;
	qint64 srcStartMs = 0;
	double offsetX = 0.0, offsetY = 0.0; // canvas fractions, independent of shared animation
	bool operator==(const TlClipOption &o) const
	{
		return sourceId == o.sourceId && srcStartMs == o.srcStartMs && offsetX == o.offsetX &&
		       offsetY == o.offsetY;
	}
	bool operator!=(const TlClipOption &o) const { return !(*this == o); }
};

struct TlClip {
	// Session identity for locating a copied object after it moves. Undo keeps it;
	// a physical copy gets a fresh one. It is neither project data nor appearance.
	static quint64 nextObjectId()
	{
		static std::atomic<quint64> next{1};
		return next.fetch_add(1, std::memory_order_relaxed);
	}
	quint64 objectId = nextObjectId();
	// Video = a decoded media clip (also used for audio-track clips); Image = a
	// still whose duration is free; Text = a rendered caption; Effect = a grade
	// applied to everything composited below its track, for its own duration.
	enum class Type { Video, Text, Image, Effect };
	Type type = Type::Video;

	// Stills, captions and effects have no source timeline, so their length is
	// whatever the user drags it to rather than being capped by a decoder.
	bool freeDuration() const
	{
		return type == Type::Text || type == Type::Image || type == Type::Effect;
	}

	int sourceId = 0;
	qint64 srcStartMs = 0;
	qint64 srcEndMs = 0;
	double speed = 1.0;
	qint64 outStartMs = 0; // position on the output timeline

	// Base pose (used when there are no keyframes, and as the seed for the first
	// keyframe). Kept as flat fields so existing code and persistence stay simple.
	double posX = 0.5;
	double posY = 0.5;
	double scale = 1.0;
	double rotation = 0.0; // degrees clockwise
	double opacity = 1.0;
	QRect crop;          // source-pixel crop (null/empty = whole frame)

	// Zoom/position animation. Empty = the static base pose above. Sorted by tMs.
	QVector<TlKeyframe> keys;

	// Text clips only.
	TlText text;
	// A generated subtitle's words with the times they are spoken, relative to
	// the clip's start (see TextSubtitle.hpp). Empty on a hand-typed caption.
	QVector<ClipWordTime> words;

	// Transform scripts, applied in order. Each one starts from what the previous
	// left behind, so a script that only defines scale() composes with one that
	// only defines position(); where two define the same channel, the later entry
	// wins. Channels no script defines fall through to the pose/keyframes above.
	QVector<TlScript> scripts;

	// Effect clips only: which effect, its parameters and its keyframes.
	FxSpec fx;

	// Components. The direction this editor is moving: every clip feature is a
	// component in an ordered list, built-in or user-written alike. They run
	// alongside the fields above for now — the pose, fx and scripts are being
	// ported to components one at a time, and until that is finished both
	// describe part of the clip.
	QVector<ComponentInstance> components;

	// What to call an effect clip on the timeline. Its components decide, when
	// it has any: swapping Brightness for Blur must not leave the strip still
	// saying "Brightness". Falls back to the fx field for a project that has not
	// been migrated yet.
	QString effectLabel(const std::function<QString(const QString &)> &nameOf) const
	{
		if (!fx.name.isEmpty())
			return fx.name; // a name the user typed always wins
		if (components.isEmpty())
			return fx.enabled ? QString::fromLatin1(fxTypeName(fx.type)) : QStringLiteral("Empty effect");
		QStringList parts;
		for (const ComponentInstance &ci : components)
			parts << nameOf(ci.typeId);
		return parts.join(QStringLiteral(" + "));
	}

	// A fresh effect clip, as a component. Both places that make one call this,
	// so "what a new Brightness looks like" is written once.
	static ComponentInstance newEffectComponent(const QString &typeId,
						    const QMap<QString, double> &defaults)
	{
		ComponentInstance ci;
		ci.typeId = typeId;
		ci.instanceId = QStringLiteral("fx");
		for (auto it = defaults.cbegin(); it != defaults.cend(); ++it)
			ci.props.insert(it.key(), it.value());
		return ci;
	}

	// How this clip ARRIVES when it overlaps the one before it on its track.
	// The overlap itself is the transition's duration, so there is nothing here
	// to keep in sync with the clips' positions.
	TlTransition transition;

	// Non-zero on a clip a SOUND RULE placed (the id of the rule, see
	// TlSoundRule), or kSoundFromComponent (-1) on one a Sound component on
	// another clip placed. Such a clip is regenerated from the rule whenever the
	// timeline changes, so it is not the user's to move: deleting the rule, or
	// "Convert to normal clips" on the Sounds lane, is how it becomes theirs.
	int soundRule = 0;

	// Linked clips: non-zero on clips that belong together and move as one --
	// a text-to-speech narration and its subtitles. Clicking any of them
	// selects all of them (TimelineView), so a drag or a nudge moves the lot;
	// "Unlink" on any of them sets it back to 0 on the whole group. An id, not
	// an index: it survives clips being reordered, added and removed around it.
	int link = 0;
	int group = 0; // persistent editing group; zero means ungrouped
	bool favorite = false; // this edited clip is a favorite opening for Spark
	// Spark: in every video, picked as one of its favorites (it counts toward
	// the favorites range and follows the favorite position).
	bool sparkMust = false;
	// Spark: every video opens with this clip; several are taken in turn.
	bool sparkOpener = false;

	// A text-to-speech narration's audio clip: how it was made (TtsSpec, as
	// compact JSON), so "Re-speak this sentence" can make a new take of one
	// sentence in the same voice. Empty on every other clip.
	QString tts;

	// A Random clip: the footage choices for this slot, one per version of the
	// video (Export > Variations), the way a Random text has its texts. Empty
	// on an ordinary clip. Entry `clipShown` is the one the clip plays now, and
	// for THAT entry the clip's own sourceId and srcStartMs are the truth -- the
	// entry is refreshed from them when another is shown -- so slipping,
	// trimming and previewing the shown footage need nothing special.
	// Each entry also has its own position offset on the canvas. Timeline place,
	// length, scale, rotation, effects, keys, fades and speed are shared.
	QVector<TlClipOption> clipOptions;
	int clipShown = 0;
	// Random Clip instances share only this family's footage choices. Each
	// member still owns its timeline duration, transform, animation and effects.
	QString randomClipFamily;
	bool isRandomClip() const { return !clipOptions.isEmpty(); }
	// Choice `k` as it stands: the shown one read from the clip itself.
	TlClipOption clipOptionAt(int k) const
	{
		TlClipOption option = k >= 0 && k < clipOptions.size() ? clipOptions[k] : TlClipOption{};
		if (k == clipShown) {
			option.sourceId = sourceId;
			option.srcStartMs = srcStartMs;
		}
		return option;
	}
	QPointF optionPositionOffset() const
	{
		if (clipShown < 0 || clipShown >= clipOptions.size()) {
			return {};
		}
		return {clipOptions[clipShown].offsetX, clipOptions[clipShown].offsetY};
	}
	TlTransform withOptionPosition(TlTransform pose) const
	{
		const QPointF offset = optionPositionOffset();
		pose.posX += offset.x();
		pose.posY += offset.y();
		return pose;
	}
	TlTransform positionedTransformAt(qint64 outMs) const { return withOptionPosition(transformAt(outMs)); }

	// Tags (TlTag ids, see TimelineModel::tags): what this clip IS to you --
	// "intro", "callout", "b-roll". A sound rule can fire on a tag, and
	// later a tag will carry a component preset. Any number, unordered.
	QVector<int> tags;
	bool hasTag(int id) const { return tags.contains(id); }
	void setTag(int id, bool on)
	{
		if (on && !tags.contains(id))
			tags.append(id);
		else if (!on)
			tags.removeAll(id);
	}

	// Audio-only. The fades are non-destructive: nothing is written back to the
	// media, they are evaluated as a gain at play/render time.
	double volume = 1.0;
	int fadeInMs = 15;
	int fadeOutMs = 15;
	FadeCurve fadeInCurve = FadeCurve::Linear;
	FadeCurve fadeOutCurve = FadeCurve::Linear;
	QVector<float> peaks; // whole-source amplitude buckets (for the waveform)

	// A fade can never be longer than the clip it lives on — trimming a clip
	// shorter has to pull its fades in with it, or the gain would never reach
	// full and the clip would sound broken for no visible reason.
	void clampFades()
	{
		const int dur = int(std::min<qint64>(outDurationMs(), std::numeric_limits<int>::max()));
		fadeInMs = std::clamp(fadeInMs, 0, dur);
		fadeOutMs = std::clamp(fadeOutMs, 0, dur);
	}

	// Gain this clip's fades apply at `outMs`. Both fades are multiplied, so a
	// clip too short to hold them separately dips in the middle instead of
	// jumping — smooth either way, never a click.
	double fadeGainAt(qint64 outMs) const
	{
		const qint64 off = outMs - outStartMs;
		const qint64 dur = outDurationMs();
		if (off < 0 || off > dur)
			return 0.0;
		double g = 1.0;
		if (fadeInMs > 0 && off < fadeInMs)
			g *= fadeGain(fadeInCurve, double(off) / double(fadeInMs));
		if (fadeOutMs > 0 && off > dur - fadeOutMs)
			g *= fadeGain(fadeOutCurve, double(dur - off) / double(fadeOutMs));
		return std::clamp(g, 0.0, 1.0);
	}

	qint64 srcLenMs() const { return std::max<qint64>(0, srcEndMs - srcStartMs); }
	qint64 outDurationMs() const
	{
		const double sp = speed > 0.01 ? speed : 1.0;
		return std::max<qint64>(1, qint64(std::llround(double(srcLenMs()) / sp)));
	}
	qint64 outEndMs() const { return outStartMs + outDurationMs(); }
	bool coversOutput(qint64 ms) const { return ms >= outStartMs && ms < outEndMs(); }
	// Source-time under an output-time position inside this clip.
	qint64 srcAtOutput(qint64 outMs) const
	{
		const qint64 off = std::clamp<qint64>(outMs - outStartMs, 0, outDurationMs());
		return srcStartMs + qint64(std::llround(double(off) * (speed > 0.01 ? speed : 1.0)));
	}
	// An export's frame clock can fall between milliseconds. Keep that
	// fraction through speed changes, then round only the source decode time.
	double srcAtOutputTime(double outMs) const
	{
		const double off = std::clamp(outMs - double(outStartMs), 0.0, double(outDurationMs()));
		return double(srcStartMs) + off * (speed > 0.01 ? speed : 1.0);
	}

	TlTransform baseTransform() const
	{
		return TlTransform{posX, posY, scale, rotation, opacity};
	}
	void setBaseTransform(const TlTransform &t)
	{
		posX = t.posX;
		posY = t.posY;
		scale = t.scale;
		rotation = t.rotation;
		opacity = t.opacity;
	}

	// The pose at an OUTPUT-time position: the base pose when un-keyframed, else
	// the interpolated keyframe track (clamped to the first/last key outside the
	// keyed range).
	TlTransform transformAt(qint64 outMs) const
	{
		if (keys.isEmpty())
			return baseTransform();
		const qint64 t = outMs - outStartMs;
		TlTransform out = baseTransform();

		// Each channel walks only the keys that actually pin it, so a Position
		// key at 1s and a Scale key at 3s animate independently instead of one
		// dragging the other along. Outside a channel's keyed range it holds the
		// nearest key, as before.
		auto solve = [&](int lane, double TlTransform::*field) {
			int first = -1, last = -1;
			for (int i = 0; i < keys.size(); ++i) {
				if (!keys[i].channel(lane).on)
					continue;
				if (first < 0)
					first = i;
				last = i;
			}
			if (first < 0)
				return; // this channel isn't keyed: keep the base pose
			if (t <= keys[first].tMs) {
				out.*field = keys[first].tf.*field;
				return;
			}
			if (t >= keys[last].tMs) {
				out.*field = keys[last].tf.*field;
				return;
			}
			int a = first, b = -1;
			for (int i = first; i <= last; ++i) {
				if (!keys[i].channel(lane).on)
					continue;
				if (keys[i].tMs <= t)
					a = i;
				else {
					b = i;
					break;
				}
			}
			if (b < 0) {
				out.*field = keys[a].tf.*field;
				return;
			}
			const qint64 span = std::max<qint64>(1, keys[b].tMs - keys[a].tMs);
			const TlKeyChannel &ch = keys[a].channel(lane);
			const double u = tlEaseAt(ch.ease,
						  std::clamp(double(t - keys[a].tMs) / double(span),
							     0.0, 1.0),
						  ch.bez1, ch.bez2);
			const double p = keys[a].tf.*field, q = keys[b].tf.*field;
			out.*field = p + (q - p) * u;
		};
		// Position is one channel driving two fields, so X and Y can never
		// disagree about which keys they are between.
		solvePosition(t, out);
		solve(TlLaneScale, &TlTransform::scale);
		solve(TlLaneRot, &TlTransform::rotation);
		solve(TlLaneOpacity, &TlTransform::opacity);
		return out;
	}

	// Position: the same walk as the other channels, plus the curve. A
	// segment whose first key is curved follows a cubic Bezier (that key's
	// OUT handle, the next key's IN handle) at an even pace: the ease says how
	// far ALONG the path, by length, the clip is (PathCurve.hpp).
	void solvePosition(qint64 t, TlTransform &out) const
	{
		const QVector<int> pk = keysOnLane(TlLanePos);
		if (pk.isEmpty())
			return;
		const TlKeyframe &first = keys[pk.first()], &last = keys[pk.last()];
		if (t <= first.tMs) {
			out.posX = first.tf.posX;
			out.posY = first.tf.posY;
			return;
		}
		if (t >= last.tMs) {
			out.posX = last.tf.posX;
			out.posY = last.tf.posY;
			return;
		}
		int j = 0;
		while (j + 1 < pk.size() && keys[pk[j + 1]].tMs <= t)
			++j;
		if (j + 1 >= pk.size()) {
			out.posX = keys[pk[j]].tf.posX;
			out.posY = keys[pk[j]].tf.posY;
			return;
		}
		const TlKeyframe &a = keys[pk[j]], &b = keys[pk[j + 1]];
		const qint64 span = std::max<qint64>(1, b.tMs - a.tMs);
		const double u = tlEaseAt(a.pos.ease, std::clamp(double(t - a.tMs) / double(span), 0.0, 1.0), a.pos.bez1,
					  a.pos.bez2);
		const QPointF p0(a.tf.posX, a.tf.posY), p3(b.tf.posX, b.tf.posY);
		if (!a.curvedPath) {
			const QPointF p = p0 + (p3 - p0) * u;
			out.posX = p.x();
			out.posY = p.y();
			return;
		}
		QPointF inA, outA, inB, outB;
		pathHandles(pk[j], inA, outA);
		pathHandles(pk[j + 1], inB, outB);
		const QPointF p = path_curve::pointAlong(p0, p0 + outA, p3 + inB, p3, u);
		out.posX = p.x();
		out.posY = p.y();
	}

	// Key `i`'s path handles as offsets from its position: the stored ones once
	// dragged, otherwise the automatic smooth ones from its neighbours on the
	// position lane.
	void pathHandles(int i, QPointF &in, QPointF &out) const
	{
		if (i < 0 || i >= keys.size()) {
			in = out = QPointF();
			return;
		}
		const TlKeyframe &k = keys[i];
		if (k.handlesManual) {
			in = QPointF(k.inX, k.inY);
			out = QPointF(k.outX, k.outY);
			return;
		}
		const QVector<int> pk = keysOnLane(TlLanePos);
		const int j = int(pk.indexOf(i));
		const QPointF cur(k.tf.posX, k.tf.posY);
		QPointF prev, next;
		const bool hasPrev = j > 0, hasNext = j >= 0 && j + 1 < pk.size();
		if (hasPrev)
			prev = QPointF(keys[pk[j - 1]].tf.posX, keys[pk[j - 1]].tf.posY);
		if (hasNext)
			next = QPointF(keys[pk[j + 1]].tf.posX, keys[pk[j + 1]].tf.posY);
		path_curve::autoHandles(cur, hasPrev ? &prev : nullptr, hasNext ? &next : nullptr, in, out);
	}

	// Keys that pin `lane`, in time order — what one tab of the keyframe editor
	// shows.
	QVector<int> keysOnLane(int lane) const
	{
		QVector<int> out;
		for (int i = 0; i < keys.size(); ++i)
			if (keys[i].channel(lane).on)
				out.append(i);
		return out;
	}

	// Insert (or replace) a keyframe at an output-time position. The first
	// keyframe added seeds from the base pose so nothing jumps.
	// `lanes` is a mask of 1<<TlLane... — which channels the new key pins.
	// The default pins all of them, which is what the Inspector's one-button
	// "Key" does and what every existing caller means.
	void setKeyframeAt(qint64 outMs, const TlTransform &tf,
			   TlEase ease = TlEase::EaseInOut, int lanes = 0xF)
	{
		const qint64 t = std::clamp<qint64>(outMs - outStartMs, 0, outDurationMs());
		for (TlKeyframe &k : keys) {
			if (std::llabs(k.tMs - t) <= 1) { // replace the one at this time
				k.tf = tf;
				for (int l = 0; l < kTlLaneCount; ++l)
					if (lanes & (1 << l))
						k.channel(l).on = true;
				return;
			}
		}
		TlKeyframe k;
		k.tMs = t;
		k.tf = tf;
		for (int l = 0; l < kTlLaneCount; ++l) {
			k.channel(l).on = (lanes & (1 << l)) != 0;
			k.channel(l).ease = ease;
		}
		int at = 0;
		while (at < keys.size() && keys[at].tMs < t)
			++at;
		keys.insert(at, k);
	}

	// Drop a channel from a key, removing the key entirely once it pins nothing.
	void clearKeyLane(int index, int lane)
	{
		if (index < 0 || index >= keys.size())
			return;
		keys[index].channel(lane).on = false;
		for (int l = 0; l < kTlLaneCount; ++l)
			if (keys[index].channel(l).on)
				return;
		keys.remove(index);
	}

	// Put the keys back in time order (a drag can move one past its neighbour).
	void sortKeys()
	{
		std::stable_sort(keys.begin(), keys.end(),
				 [](const TlKeyframe &a, const TlKeyframe &b) { return a.tMs < b.tMs; });
	}

	int keyframeIndexAt(qint64 outMs, qint64 tolMs = 40) const
	{
		const qint64 t = outMs - outStartMs;
		for (int i = 0; i < keys.size(); ++i)
			if (std::llabs(keys[i].tMs - t) <= tolMs)
				return i;
		return -1;
	}

	bool operator==(const TlClip &o) const
	{
		return type == o.type && sourceId == o.sourceId && srcStartMs == o.srcStartMs &&
		       srcEndMs == o.srcEndMs && speed == o.speed && outStartMs == o.outStartMs && posX == o.posX &&
		       posY == o.posY && scale == o.scale && rotation == o.rotation && opacity == o.opacity &&
		       crop == o.crop && keys == o.keys && text == o.text && words == o.words && scripts == o.scripts &&
		       fx == o.fx && components == o.components && transition == o.transition &&
		       soundRule == o.soundRule && link == o.link && group == o.group && favorite == o.favorite &&
		       sparkMust == o.sparkMust && sparkOpener == o.sparkOpener && tts == o.tts && tags == o.tags &&
		       clipOptions == o.clipOptions && clipShown == o.clipShown &&
		       randomClipFamily == o.randomClipFamily && volume == o.volume && fadeInMs == o.fadeInMs &&
		       fadeOutMs == o.fadeOutMs && fadeInCurve == o.fadeInCurve && fadeOutCurve == o.fadeOutCurve;
	}
};

// The keyframe the Prev/Next buttons should jump to from `relMs` (a clip-time
// position), or -1 when there is nowhere to go.
//
// Wraps: past the last key, Next returns the first. Without that, pressing Next
// on the final key of three does nothing at all, which reads as a broken button
// rather than as having reached the end.
//
// The +/-1 ms deadband stops "next" from re-selecting the key you are already
// sitting on, which is why this is not just a lower_bound.
inline int stepKeyIndex(const QVector<TlKeyframe> &keys, qint64 relMs, int dir)
{
	if (keys.isEmpty())
		return -1;
	if (dir > 0) {
		for (int i = 0; i < keys.size(); ++i)
			if (keys[i].tMs > relMs + 1)
				return i;
		return keys.size() > 1 ? 0 : -1; // wrap; a lone key has nowhere to go
	}
	for (int i = keys.size() - 1; i >= 0; --i)
		if (keys[i].tMs < relMs - 1)
			return i;
	return keys.size() > 1 ? keys.size() - 1 : -1;
}

// The keyframe list's reordering: drag a row, or "Move to first/last". Keys are
// kept in time order, so moving a key in the list cannot mean moving it in
// time; it means "this framing should happen at that point in the sequence".
// The POSES change order and the times stay where they are: `order[i]` is the
// old index of the key whose pose plays at slot i, and the times are dealt back
// out in their old order. A key's pose travels with everything it carries --
// which channels it pins, its easing, its path shape and handles. False (and
// nothing changed) unless `order` is a permutation that actually moves a key.
inline bool reorderKeyPoses(QVector<TlKeyframe> &keys, const QVector<int> &order)
{
	const int n = keys.size();
	if (order.size() != n)
		return false;
	QVector<bool> seen(n, false);
	bool moved = false;
	for (int i = 0; i < n; ++i) {
		const int o = order[i];
		if (o < 0 || o >= n || seen[o])
			return false;
		seen[o] = true;
		moved = moved || o != i;
	}
	if (!moved)
		return false;
	QVector<TlKeyframe> out;
	out.reserve(n);
	for (int i = 0; i < n; ++i) {
		out.append(keys[order[i]]);
		out.back().tMs = keys[i].tMs;
	}
	keys = out;
	return true;
}

// One key's pose to another slot, the rest shifting along to make room.
inline bool moveKeyPose(QVector<TlKeyframe> &keys, int from, int to)
{
	const int n = keys.size();
	if (from < 0 || from >= n || to < 0 || to >= n || from == to)
		return false;
	QVector<int> order(n);
	for (int i = 0; i < n; ++i)
		order[i] = i;
	order.move(from, to);
	return reorderKeyPoses(keys, order);
}

// "Reset value": the key frames the whole picture again -- 100%, centred,
// upright. Position and scale are pinned so the reset shows even on a key that
// only held, say, rotation; opacity is left alone, as it is not framing.
inline void resetKeyFraming(TlKeyframe &k)
{
	k.tf.posX = 0.5;
	k.tf.posY = 0.5;
	k.tf.scale = 1.0;
	k.tf.rotation = 0.0;
	k.pos.on = true;
	k.scale.on = true;
}

// A whole key gone (every channel it pins). A single key left over is just a
// static pose, so it becomes the clip's base framing and the animation ends.
inline bool removeKeyframe(TlClip &c, int idx)
{
	if (idx < 0 || idx >= c.keys.size())
		return false;
	c.keys.remove(idx);
	if (c.keys.size() == 1) {
		c.setBaseTransform(c.keys.front().tf);
		c.keys.clear();
	}
	return true;
}

// Every moment this clip has a keyframe at, whatever KIND of keyframe it is.
//
// A clip can be animated four different ways -- the pose (`keys`), an effect's
// parameters (`fx.keys`), a Spotlight area's pose (`fx.spot`), and any keyed
// component property -- and until now only the first was visible on the
// timeline. A clip animated entirely through an effect or a component read as
// not animated at all.
//
// Times are CLIP-RELATIVE output ms, which is what every caller draws and hit
// tests against. Spotlight keys are the exception in storage -- they are
// absolute output time (see SpotKey) -- so they are converted here, once,
// rather than at each of the three call sites.
//
// A callback rather than a returned vector because the magnet calls this for
// every clip in the project on every mouse-move of a drag; clipKeyTimes()
// below is the allocating convenience for the paths that want a list.
template <typename F> inline void forEachClipKeyTime(const TlClip &c, F &&fn)
{
	const qint64 dur = c.outDurationMs();
	const auto emit1 = [&](qint64 t) {
		if (t >= 0 && t <= dur)
			fn(t);
	};
	for (const TlKeyframe &k : c.keys)
		emit1(k.tMs);
	for (const FxKey &k : c.fx.keys)
		emit1(k.tMs);
	for (const SpotMask &m : c.fx.spot.masks)
		for (const SpotKey &k : m.keys)
			emit1(k.tMs - c.outStartMs); // stored in OUTPUT time
	for (const ComponentInstance &ci : c.components)
		for (auto it = ci.keys.cbegin(); it != ci.keys.cend(); ++it)
			for (const PropKey &k : *it)
				emit1(k.tMs);
}

// Is this clip animated at all? The cheap question, for the paint path that
// asks it of every clip before deciding whether the clip is worth drawing
// anything inside -- gathering and sorting the times to find out would be work
// done for the answer "no".
inline bool clipHasKeys(const TlClip &c)
{
	bool any = false;
	forEachClipKeyTime(c, [&](qint64) { any = true; });
	return any;
}

// The same times, sorted and de-duplicated: one entry per MOMENT, however many
// channels are keyed there. That is the unit the timeline shows and moves --
// a column of keys, not one key of one channel.
inline QVector<qint64> clipKeyTimes(const TlClip &c)
{
	QVector<qint64> out;
	forEachClipKeyTime(c, [&](qint64 t) { out.append(t); });
	std::sort(out.begin(), out.end());
	out.erase(std::unique(out.begin(), out.end()), out.end());
	return out;
}

// Move every key at `fromMs` to `toMs` (both clip-relative output ms).
//
// Refuses -- and reports false -- when another key column already sits at the
// destination. Two columns landing on one instant would silently merge channels
// that were separate, and there is no undo for "which of these two keys was the
// one I dragged". Refusing turns a neighbour into a wall the drag stops at,
// which is what a clip hitting another clip already does.
inline bool retimeClipKeys(TlClip &c, qint64 fromMs, qint64 toMs)
{
	const qint64 dur = c.outDurationMs();
	toMs = std::clamp<qint64>(toMs, 0, dur);
	if (toMs == fromMs)
		return false;
	bool occupied = false;
	forEachClipKeyTime(c, [&](qint64 t) {
		if (t == toMs)
			occupied = true;
	});
	if (occupied)
		return false;

	bool moved = false;
	for (TlKeyframe &k : c.keys)
		if (k.tMs == fromMs) {
			k.tMs = toMs;
			moved = true;
		}
	std::sort(c.keys.begin(), c.keys.end(),
		  [](const TlKeyframe &a, const TlKeyframe &b) { return a.tMs < b.tMs; });

	for (FxKey &k : c.fx.keys)
		if (k.tMs == fromMs) {
			k.tMs = toMs;
			moved = true;
		}
	std::sort(c.fx.keys.begin(), c.fx.keys.end(),
		  [](const FxKey &a, const FxKey &b) { return a.tMs < b.tMs; });

	for (SpotMask &m : c.fx.spot.masks) {
		for (SpotKey &k : m.keys)
			if (k.tMs - c.outStartMs == fromMs) {
				k.tMs = c.outStartMs + toMs;
				moved = true;
			}
		std::sort(m.keys.begin(), m.keys.end(),
			  [](const SpotKey &x, const SpotKey &y) { return x.tMs < y.tMs; });
	}

	for (ComponentInstance &ci : c.components)
		for (auto it = ci.keys.begin(); it != ci.keys.end(); ++it) {
			for (PropKey &k : *it)
				if (k.tMs == fromMs) {
					k.tMs = toMs;
					moved = true;
				}
			std::sort(it->begin(), it->end(),
				  [](const PropKey &a, const PropKey &b) { return a.tMs < b.tMs; });
		}
	return moved;
}

// Delete every key at `tMs` (clip-relative output ms), of every kind. Returns
// true if anything went.
//
// An emptied property key list is erased rather than left behind: propAt()
// treats "has a keys entry" as "is animated", so an empty vector would leave
// the property looking keyed with nothing in it.
inline bool removeClipKeysAt(TlClip &c, qint64 tMs)
{
	bool gone = false;
	const auto cut = [&](auto &vec, auto pred) {
		const int before = vec.size();
		vec.erase(std::remove_if(vec.begin(), vec.end(), pred), vec.end());
		if (vec.size() != before)
			gone = true;
	};
	cut(c.keys, [&](const TlKeyframe &k) { return k.tMs == tMs; });
	cut(c.fx.keys, [&](const FxKey &k) { return k.tMs == tMs; });
	for (SpotMask &m : c.fx.spot.masks)
		cut(m.keys, [&](const SpotKey &k) { return k.tMs - c.outStartMs == tMs; });
	for (ComponentInstance &ci : c.components) {
		for (auto it = ci.keys.begin(); it != ci.keys.end();) {
			cut(*it, [&](const PropKey &k) { return k.tMs == tMs; });
			it = it->isEmpty() ? ci.keys.erase(it) : std::next(it);
		}
	}
	return gone;
}

// Hand a split clip's fades to the two halves it became: the head keeps the
// fade-in, the tail keeps the fade-out, neither inherits the other's, and both
// are pulled in to fit. Shared by the two split paths so a context-menu split
// and a playhead split can't drift apart.
inline void splitFades(TlClip &head, TlClip &tail)
{
	tail.fadeInMs = 0;
	tail.fadeInCurve = head.fadeInCurve;
	head.fadeOutMs = 0;
	head.fadeOutCurve = tail.fadeOutCurve;
	head.clampFades();
	tail.clampFades();
}

struct TlTrack {
	// Effect is its own kind so the timeline can draw it apart, only accept
	// effect clips onto it, and know where in the composite it belongs.
	enum class Kind { Video, Audio, Effect };
	Kind kind = Kind::Video;
	QString name;
	// Per-track switches. `hidden` takes a picture lane out of the composite
	// (video keeps its audio; an effect lane stops grading), and `muted`
	// silences the track's audio (a video track has both). `locked`
	// blocks every edit but still previews/renders. `ripple` closes the gap when
	// a clip is deleted from this track. `rippleSpeed` moves later clips when a
	// speed change alters a clip's duration, independently of deletion ripple.
	bool muted = false;
	bool hidden = false;
	bool locked = false;
	bool ripple = false;
	bool rippleSpeed = false;
	// Solo: while ANY sound-carrying lane is soloed, only soloed lanes play.
	// Independent of `muted` -- a lane that is both is silent, as on a desk --
	// and see TimelineModel::trackAudible for the one place that combines them.
	bool solo = false;
	// Level for the whole lane, 0..2 like a clip's volume, and multiplied with
	// it: the balance between narration and music is one number per lane, not
	// a slider on every clip.
	double gain = 1.0;
	QColor color = QColor(0x3a, 0x6e, 0xa5); // clip tint (random pastel when created)
	QVector<TlClip> clips; // unordered; painting/compositing sorts by outStartMs

	// The Sounds lane: the audio lane the sound rules write their clips onto.
	// Made (locked, at the bottom) the first time a rule produces a clip, and
	// its rule-made clips are replaced wholesale on every change. At most one.
	bool autoSounds = false;

	// This lane appeared on its own -- a drop between two lanes, or a clip
	// added when there was no lane of its kind -- rather than being asked for.
	// Only such a lane is tidied away again when its last clip leaves it: one
	// the user created, renamed or coloured is theirs to keep, empty or not.
	// Deliberately NOT saved and NOT part of equality: after a reload every
	// lane is treated as the user's, which is the safe way round, and the flag
	// must not make two otherwise identical timelines compare unequal.
	bool autoLane = false;

	// "V2", "A1", "FX3": the names the timeline hands out itself. Renumbering
	// after a lane is added or removed only touches these, so a name the user
	// typed survives every later edit to the track list.
	static bool isAutoName(const QString &n)
	{
		if (n.isEmpty())
			return true;
		int i = 0;
		if (n.startsWith(QLatin1String("FX")))
			i = 2;
		else if (n.at(0) == QLatin1Char('V') || n.at(0) == QLatin1Char('A'))
			i = 1;
		else
			return false;
		if (i >= n.size())
			return false;
		for (; i < n.size(); ++i)
			if (!n.at(i).isDigit())
				return false;
		return true;
	}

	// Which switches make sense for a kind. Hide is about the picture, so any
	// picture lane has it -- an effect lane included, which is how you A/B a
	// grade without deleting it. Mute is about sound, which an effect lane
	// does not carry.
	static bool kindCanHide(Kind k) { return k != Kind::Audio; }
	static bool kindCanMute(Kind k) { return k != Kind::Effect; }
	// Solo and gain go wherever Mute goes: they are all about the sound.
	static bool kindHasSound(Kind k) { return kindCanMute(k); }

	// The clip covering an output-time position (topmost = last added wins on
	// overlap). Returns -1 when none.
	int clipAt(qint64 outMs) const
	{
		for (int i = clips.size() - 1; i >= 0; --i)
			if (clips[i].coversOutput(outMs))
				return i;
		return -1;
	}

	// The two clips in an overlap at `outMs`, if there is one: `*outgoing` is
	// the earlier, `*incoming` the later. Returns false when at most one clip
	// covers this instant. Only ever two -- a three-way pile-up is not a
	// transition anyone means, so the latest pair wins.
	bool overlapAt(qint64 outMs, int *outgoing, int *incoming) const
	{
		int a = -1, b = -1;
		for (int i = 0; i < clips.size(); ++i) {
			if (!clips[i].coversOutput(outMs))
				continue;
			if (a < 0 || clips[i].outStartMs < clips[a].outStartMs) {
				b = (a >= 0 && (b < 0 || clips[a].outStartMs > clips[b].outStartMs)) ? a : b;
				a = i;
			} else if (b < 0 || clips[i].outStartMs > clips[b].outStartMs) {
				b = i;
			}
		}
		if (a < 0 || b < 0 || a == b)
			return false;
		if (outgoing)
			*outgoing = a;
		if (incoming)
			*incoming = b;
		return true;
	}

	// Milliseconds the clip at `index` overlaps the clip that ends inside it —
	// i.e. the length of its incoming transition. 0 when it has none.
	qint64 overlapBefore(int index) const
	{
		if (index < 0 || index >= clips.size())
			return 0;
		const TlClip &me = clips[index];
		qint64 best = 0;
		for (int i = 0; i < clips.size(); ++i) {
			if (i == index)
				continue;
			const TlClip &o = clips[i];
			// Only a clip that STARTS earlier can be the outgoing one.
			if (o.outStartMs >= me.outStartMs)
				continue;
			const qint64 ov = std::min(o.outEndMs(), me.outEndMs()) - me.outStartMs;
			best = std::max(best, std::max<qint64>(0, ov));
		}
		return best;
	}

	// overlapBefore() for EVERY clip at once, in one pass.
	//
	// Painting the track and hit-testing its transitions both need the answer
	// for every clip, and calling overlapBefore() in a loop is O(clips²) — on a
	// busy track that showed up directly in the paint and in every mouse-move.
	// Sorted by start, the answer is just "the furthest end reached by anything
	// that starts strictly earlier", which one sweep carries along.
	QVector<qint64> overlapsBefore() const
	{
		QVector<qint64> out(clips.size(), 0);
		QVector<int> order(clips.size());
		for (int i = 0; i < clips.size(); ++i)
			order[i] = i;
		std::sort(order.begin(), order.end(), [this](int a, int b) {
			return clips[a].outStartMs < clips[b].outStartMs;
		});
		qint64 reach = std::numeric_limits<qint64>::min(); // furthest end so far
		int i = 0;
		while (i < order.size()) {
			// Clips sharing a start must all see the same `reach`: none of
			// them is "strictly earlier" than another.
			int j = i;
			const qint64 start = clips[order[i]].outStartMs;
			while (j < order.size() && clips[order[j]].outStartMs == start)
				++j;
			for (int k = i; k < j; ++k) {
				const TlClip &me = clips[order[k]];
				if (reach > std::numeric_limits<qint64>::min())
					out[order[k]] = std::max<qint64>(
						0, std::min(reach, me.outEndMs()) - me.outStartMs);
			}
			for (int k = i; k < j; ++k)
				reach = std::max(reach, clips[order[k]].outEndMs());
			i = j;
		}
		return out;
	}

	// Are these two clips, in this order, the two halves of one split?
	//
	// Not merely "they touch". A split leaves the source time running straight
	// through the join, so deleting the seam would put the original clip back --
	// which is the thing worth telling apart on screen. Two unrelated pieces of
	// footage that happen to abut are a different edit and read differently.
	//
	// Stills, captions and effects have no source clock (splitAtPlayhead
	// rewrites their src range outright), so for those the test is same source
	// and, for a caption, the same text: continuity has to be shown some other
	// way or not claimed at all.
	static bool isSplitPair(const TlClip &a, const TlClip &b)
	{
		if (a.type != b.type || a.outEndMs() != b.outStartMs)
			return false;
		if (a.type == TlClip::Type::Text)
			return a.text == b.text;
		if (a.type == TlClip::Type::Effect)
			return false; // an effect has neither a source nor a source time
		if (a.sourceId != b.sourceId || a.sourceId == 0)
			return false;
		if (a.freeDuration()) // a still: one file, no clock to be continuous in
			return true;
		return !(qAbs(a.speed - b.speed) > 1e-9) && a.srcEndMs == b.srcStartMs;
	}

	// Where on the output timeline this track's splits are, in ms.
	//
	// Two passes over the clips rather than a pair of nested loops, for the same
	// reason overlapsBefore() has one sweep: this is wanted on every repaint and
	// every mouse-move, and O(clips^2) there is felt on a busy track. Indexing
	// by end time also gets the answer right when clips are not in start order
	// and when a third clip starts at the same instant, which a
	// compare-with-your-neighbour sweep would miss.
	//
	// A MULTI-hash, and that is the whole subtlety. Several clips can end at the
	// same instant -- routine on a track carrying transitions, where clips
	// overlap by design -- and QHash::insert REPLACES on a duplicate key, so a
	// plain QHash remembered only the last of them. When the one it kept was not
	// the split's other half, the seam was simply not drawn: a real split with
	// no valley on it, which is the one thing this is for.
	QVector<qint64> splitSeams() const
	{
		QMultiHash<qint64, int> endsAt; // output ms -> every clip ending there
		endsAt.reserve(clips.size());
		for (int i = 0; i < clips.size(); ++i)
			endsAt.insert(clips[i].outEndMs(), i);
		QVector<qint64> out;
		for (const TlClip &c : clips) {
			for (auto it = endsAt.constFind(c.outStartMs);
			     it != endsAt.constEnd() && it.key() == c.outStartMs; ++it) {
				if (isSplitPair(clips[it.value()], c)) {
					out.append(c.outStartMs);
					break; // one seam per join, however many clips end here
				}
			}
		}
		std::sort(out.begin(), out.end());
		out.erase(std::unique(out.begin(), out.end()), out.end());
		return out;
	}

	bool operator==(const TlTrack &o) const
	{
		return kind == o.kind && name == o.name && muted == o.muted && hidden == o.hidden &&
		       locked == o.locked && ripple == o.ripple && rippleSpeed == o.rippleSpeed && solo == o.solo &&
		       qAbs(gain - o.gain) < 1e-9 && color == o.color && clips == o.clips &&
		       autoSounds == o.autoSounds;
	}
};

// A sound that plays whenever a KIND of thing happens on the timeline: every
// crossfade gets the same whoosh, every still that pops in the same click,
// every typing caption the same clatter. The rule is the source of truth; the
// clips it produces (TlClip::soundRule) are derived, rebuilt from the rules
// and the timeline on every edit -- see SoundRules::apply -- and land on the
// one lane marked TlTrack::autoSounds. A new caption added tomorrow gets its
// sound without anyone remembering to add it.
// A named, coloured label the project hands out, for clips to carry (see
// TlClip::tags). The tag is the thing rules and, later, component presets
// hang off; a clip only refers to it by id, so renaming is one edit.
struct TlTag {
	int id = 0; // > 0, stable within the project
	QString name;
	QColor color = QColor(0x6c, 0x8e, 0xb8);
	bool operator==(const TlTag &o) const { return id == o.id && name == o.name && color == o.color; }
	bool operator!=(const TlTag &o) const { return !(*this == o); }
};

// How a Spark export uses the favorites (see Spark.hpp). Saved with the
// project. The defaults are Spark's original behaviour: every favorite, all
// of them first.
struct TlSparkSettings {
	// Random: shuffled in with the other clips, anywhere.
	enum class Placement { First = 0, Spread = 1, Ends = 2, Random = 3 };
	int favoritesMin = -1; // favorites per video, from..to; -1 = all of them
	int favoritesMax = -1;
	Placement placement = Placement::First;
	bool operator==(const TlSparkSettings &o) const
	{
		return favoritesMin == o.favoritesMin && favoritesMax == o.favoritesMax && placement == o.placement;
	}
	bool operator!=(const TlSparkSettings &o) const { return !(*this == o); }
	bool isDefault() const { return *this == TlSparkSettings{}; }
};

struct TlSoundRule {
	enum class Trigger {
		AnyTransition = 0, // every enabled transition, whatever its type
		Transition,        // transitions of `transitionType` only
		ImageAppears,      // a still starts
		TextAppears,       // a caption starts
		VideoStarts,       // a media clip starts on a picture lane
		Component,         // a clip carrying the component `componentId` starts
		AnyClipStarts,     // any clip on a picture lane starts
		Tagged,            // a clip carrying the tag `tagId` starts
		Count
	};
	int id = 0; // stable within the project; > 0
	bool enabled = true;
	Trigger trigger = Trigger::AnyTransition;
	int transitionType = 0;  // TransitionType, for Trigger::Transition
	QString componentId;     // "harpia.textType", for Trigger::Component
	int tagId = 0;           // for Trigger::Tagged
	int lane = -1;           // -1 = any picture lane, else only that track index
	int sourceId = 0;        // the sound, in the media pool (an audio source)
	QString soundName;       // what to call it in the list ("Whoosh", "click.wav")
	double volume = 1.0;     // 0..2, the clip's volume
	int offsetMs = 0;        // start this much after (or, negative, before) the event
	int maxMs = 0;           // cut the sound after this long; 0 = play it whole

	bool operator==(const TlSoundRule &o) const
	{
		return id == o.id && enabled == o.enabled && trigger == o.trigger &&
		       transitionType == o.transitionType && componentId == o.componentId &&
		       tagId == o.tagId && lane == o.lane && sourceId == o.sourceId && soundName == o.soundName &&
		       qAbs(volume - o.volume) < 1e-9 && offsetMs == o.offsetMs && maxMs == o.maxMs;
	}
	bool operator!=(const TlSoundRule &o) const { return !(*this == o); }
};

// Defaults are stored by value with the project so an earlier edit keeps its
// setup when the named preset is changed later.
struct TlProjectDefaults {
	std::optional<TlText> textStyle;
	std::optional<TlText> subtitleStyle;
	std::optional<TlTransition> transition;
	int transitionMs = 0; // 0 uses the usual clip-dependent duration
	std::optional<QJsonObject> exportSettings;

	bool operator==(const TlProjectDefaults &o) const
	{
		return textStyle == o.textStyle && subtitleStyle == o.subtitleStyle && transition == o.transition &&
		       transitionMs == o.transitionMs && exportSettings == o.exportSettings;
	}
};

// The whole timeline. Video tracks come first, then audio tracks. Index order IS
// the display order (index 0 is the top lane) and, for video, the compositing
// order: the HIGHER lane renders in FRONT, so index 0 is drawn last/on top.
struct TimelineModel {
	QColor backgroundColor = Qt::black;
	TlProjectDefaults defaults;

	// There is no project-level Inverse Selection here any more. A spotlight is
	// a CLIP on an effect track, carrying its own areas -- so it has a start and
	// an end you can see and drag, it dims only the tracks below it, and a
	// project can hold several. The whole-project version was the one case where
	// the clip spans the timeline, which the clip form covers by being dragged
	// that wide.

	// Points of interest on the output timeline, sorted, in ms. Labels are
	// optional so existing projects' numeric marker positions remain valid.
	QVector<qint64> markers;
	QMap<qint64, QString> markerLabels;
	// An output boundary, not a destructive trim: clips after it stay editable.
	// Only a positive value overrides the last clip's automatic end.
	qint64 videoEndMs = -1;

	QVector<TlTrack> tracks;

	// Linked clips (TlClip::link): an id no clip uses yet, and every clip that
	// shares `link` (none for 0), as (track, clip) pairs.
	int nextLinkId() const
	{
		int n = 1;
		for (const TlTrack &t : tracks)
			for (const TlClip &c : t.clips)
				n = std::max(n, c.link + 1);
		return n;
	}
	QVector<QPair<int, int>> linkedClips(int link) const
	{
		QVector<QPair<int, int>> out;
		if (link == 0)
			return out;
		for (int ti = 0; ti < tracks.size(); ++ti)
			for (int ci = 0; ci < tracks[ti].clips.size(); ++ci)
				if (tracks[ti].clips[ci].link == link)
					out.append({ti, ci});
		return out;
	}

	int nextGroupId() const
	{
		int n = 1;
		for (const TlTrack &t : tracks)
			for (const TlClip &c : t.clips)
				n = std::max(n, c.group + 1);
		return n;
	}
	QVector<QPair<int, int>> groupedClips(int group) const
	{
		QVector<QPair<int, int>> out;
		if (group <= 0)
			return out;
		for (int ti = 0; ti < tracks.size(); ++ti)
			for (int ci = 0; ci < tracks[ti].clips.size(); ++ci)
				if (tracks[ti].clips[ci].group == group)
					out.append({ti, ci});
		return out;
	}
	// Closure over persistent groups and media links. Used by grouping and
	// Spark, so a linked partner's group is never left behind.
	QVector<QPair<int, int>> relatedClips(QVector<QPair<int, int>> seeds,
					     bool groups = true, bool links = true) const
	{
		for (int i = 0; i < seeds.size(); ++i) {
			const auto p = seeds[i];
			const TlClip &c = tracks[p.first].clips[p.second];
			QVector<QPair<int, int>> more;
			if (groups)
				more += groupedClips(c.group);
			if (links)
				more += linkedClips(c.link);
			for (const auto &q : more)
				if (!seeds.contains(q))
					seeds.append(q);
		}
		return seeds;
	}

	// The project's tags (see TlTag). Saved, part of equality.
	QVector<TlTag> tags;
	int nextTagId() const
	{
		int n = 1;
		for (const TlTag &t : tags)
			n = std::max(n, t.id + 1);
		return n;
	}
	const TlTag *tag(int id) const
	{
		for (const TlTag &t : tags)
			if (t.id == id)
				return &t;
		return nullptr;
	}
	QString tagName(int id) const
	{
		const TlTag *t = tag(id);
		return t ? t->name : QString();
	}
	// By name, case-insensitively; nullptr when there is none.
	const TlTag *tagNamed(const QString &name) const
	{
		for (const TlTag &t : tags)
			if (t.name.compare(name.trimmed(), Qt::CaseInsensitive) == 0)
				return &t;
		return nullptr;
	}
	// Make a tag, or return the id of the one already so named. 0 for an
	// empty name.
	int ensureTag(const QString &name, const QColor &color = QColor())
	{
		const QString n = name.trimmed();
		if (n.isEmpty())
			return 0;
		if (const TlTag *t = tagNamed(n))
			return t->id;
		TlTag t;
		t.id = nextTagId();
		t.name = n;
		if (color.isValid())
			t.color = color;
		tags.append(t);
		return t.id;
	}
	// Remove a tag everywhere: the list, every clip, every rule that fired on it.
	void removeTag(int id)
	{
		for (int i = 0; i < tags.size(); ++i)
			if (tags[i].id == id) {
				tags.remove(i);
				break;
			}
		for (TlTrack &t : tracks)
			for (TlClip &c : t.clips)
				c.tags.removeAll(id);
		for (int i = soundRules.size() - 1; i >= 0; --i)
			if (soundRules[i].trigger == TlSoundRule::Trigger::Tagged && soundRules[i].tagId == id)
				soundRules.remove(i);
	}

	// Sounds for events (see TlSoundRule). Saved with the project, part of
	// equality so a rule change is an undo step.
	QVector<TlSoundRule> soundRules;
	// How Spark uses the favorites. Saved with the project; part of equality,
	// so changing it is an undo step like any other project edit.
	TlSparkSettings spark;
	int nextSoundRuleId() const
	{
		int n = 1;
		for (const TlSoundRule &r : soundRules)
			n = std::max(n, r.id + 1);
		return n;
	}
	int soundsLane() const
	{
		for (int i = 0; i < tracks.size(); ++i)
			if (tracks[i].autoSounds)
				return i;
		return -1;
	}

	int videoTrackCount() const
	{
		int n = 0;
		for (const TlTrack &t : tracks)
			if (t.kind == TlTrack::Kind::Video)
				++n;
		return n;
	}

	int audioTrackCount() const
	{
		int n = 0;
		for (const TlTrack &t : tracks)
			if (t.kind == TlTrack::Kind::Audio)
				++n;
		return n;
	}

	// Tracks that live in the picture half of the stack: video, and the effect
	// tracks interleaved among them (an effect track has to be able to sit
	// between two video tracks — that is what decides what it grades).
	static bool isPictureKind(TlTrack::Kind k) { return k != TlTrack::Kind::Audio; }
	int pictureTrackCount() const
	{
		int n = 0;
		for (const TlTrack &t : tracks)
			if (isPictureKind(t.kind))
				++n;
		return n;
	}

	// Is any lane that carries sound soloed? While one is, the others go quiet.
	// An effect lane cannot be soloed, so it never counts here even if a stale
	// flag is set on it.
	bool anySolo() const
	{
		for (const TlTrack &t : tracks)
			if (t.solo && TlTrack::kindHasSound(t.kind))
				return true;
		return false;
	}

	// Does this lane contribute to the mix? The ONE place Mute and Solo are
	// combined, so the preview, the exporter and the cache key cannot disagree:
	// not muted, carries sound, and -- while anything is soloed -- soloed too.
	bool trackAudible(const TlTrack &t) const
	{
		if (t.muted || !TlTrack::kindHasSound(t.kind))
			return false;
		return t.solo || !anySolo();
	}

	qint64 contentDurationMs() const
	{
		qint64 d = 0;
		for (const TlTrack &t : tracks)
			for (const TlClip &c : t.clips)
				d = std::max(d, c.outEndMs());
		return d;
	}

	bool hasVideoEnd() const { return videoEndMs > 0; }
	qint64 durationMs() const { return hasVideoEnd() ? videoEndMs : contentDurationMs(); }

	bool isEmpty() const
	{
		for (const TlTrack &t : tracks)
			if (!t.clips.isEmpty())
				return false;
		return true;
	}

	bool operator==(const TimelineModel &o) const
	{
		return backgroundColor == o.backgroundColor && defaults == o.defaults && tracks == o.tracks &&
		       markers == o.markers &&
		       markerLabels == o.markerLabels &&
		       videoEndMs == o.videoEndMs && soundRules == o.soundRules && tags == o.tags &&
		       spark == o.spark;
	}
	bool operator!=(const TimelineModel &o) const { return !(*this == o); }
};

} // namespace harpia
