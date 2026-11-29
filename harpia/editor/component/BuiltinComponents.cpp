#include "BuiltinComponents.hpp"

#include "KeyPressZoom.hpp"
#include "TextBullets.hpp"
#include "TextSubtitle.hpp"
#include "TextTyping.hpp"
#include "SlideMotion.hpp"

#include "../timeline/EffectClip.hpp" // the effect table, and Effects::apply
#include "../shader/GpuFx.hpp"
#include "../timeline/Spotlight.hpp" // blurInPlace -- one blur in the program, not two
#include "ComponentRegistry.hpp"

#include <QByteArray>
#include <QImage>
#include <QPainter>

#include <algorithm>
#include <cmath>

namespace harpia {

namespace {

// ---- Speed ---------------------------------------------------------------
// A time-domain component, not an effect: it changes which source instant this
// output frame samples. That is why Stage::Time exists and why Speed cannot be
// dragged below a Blur — time is settled before there are pixels to blur.
class SpeedComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		const double f = ctx.f("factor", 1.0);
		// Multiplied, so two time components compose rather than the last one
		// winning. Clamped away from zero: a factor of 0 is a still frame, and
		// dividing by it later is a crash rather than a look.
		io.timeScale *= std::max(0.01, f);
	}
};

// ---- Always Rotate -------------------------------------------------------
// The component that makes the purity rule concrete. Written the Unity way —
// `rotation += speed * dt` — this is correct during playback and wrong the
// moment anyone drags the playhead, because the accumulated value depends on
// how many frames happened to be rendered. As a function of t it is right
// everywhere, including on an export worker rendering frames out of order.
class AlwaysRotateComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		const double dps = ctx.f("degreesPerSecond", 90.0);
		// += not =, so it composes with the clip's own rotation and with any
		// other Transform component instead of overwriting their work.
		io.xf.rotation += dps * ctx.tSec();
	}
};

// ---- Always Grow ---------------------------------------------------------
// Always Rotate's counterpart for size, and the one place the two deliberately
// differ. Rotation has no natural end, so it is stated as a RATE. Growth does
// have one -- the clip's last frame -- so it is stated as a DESTINATION.
// "Half again as big by the end" still means that after the clip is trimmed,
// retimed or moved to a project at another frame rate; "0.2 per second" quietly
// means something different after every one of those.
//
// Pure, like everything here, and for the reason the header gives: it reads
// ctx.u(), the clip's own 0..1 progress, so scrubbing to the middle shows the
// middle size whether or not a single frame before it was ever rendered.
class AlwaysGrowComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		// Clamped at zero: a negative scale is a mirror, which is a different
		// feature wearing this one's clothes.
		const double endScale = std::max(0.0, ctx.f("endScale", 1.5));
		const TlEase ease = tlEaseFromInt(int(std::lround(ctx.f("ease", 0.0))));
		// *= starting from 1, not =, so the clip's own scale -- and its scale
		// keyframes, and any other Transform component -- still mean what they
		// meant. This multiplies the size the clip already has instead of
		// replacing it, the same way Always Rotate adds to its rotation.
		// tlEaseAt clamps u itself, so a clip evaluated past its end holds at
		// the final size rather than sailing on past it.
		io.xf.scale *= 1.0 + (endScale - 1.0) * tlEaseAt(ease, ctx.u());
	}
};

// ---- Slide to Position -------------------------------------------------------
// Arrive from outside the picture and settle where the clip already is; with
// Slide out, leave again at the end. The destination is the pose the stack
// has built so far, so the clip's own position (and its keyframes) decide
// where it lands. The maths is in SlideMotion.hpp.
class SlideToPositionComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		SlideSettings s;
		s.from = SlideEdge(std::clamp(int(std::lround(ctx.f("from", 0.0))), 0, kSlideEdgeCount - 1));
		s.durationMs = qint64(std::llround(std::max(0.0, ctx.f("durationMs", 500.0))));
		s.curve = SlideCurve(std::clamp(int(std::lround(ctx.f("curve", 2.0))), 0, kSlideCurveCount - 1));
		s.slideOut = ctx.b("slideOut", false);
		// 0 = back the way it came; 1.. = the edges, in slideEdgeNames order.
		s.outEdge = int(std::lround(ctx.f("outTo", 0.0))) - 1;
		io.xf = slidePoseAt(s, io.xf, ctx.tMs, ctx.durMs, ctx.canvas, ctx.srcSize);
	}
};

// ---- Sound -------------------------------------------------------------------
// Plays a sound when the clip appears (and optionally when it goes). Nothing
// to do per frame: the sounds are placed as clips on the Sounds lane by
// SoundRules::apply, from these properties, so they are seen and mixed like
// every other audio clip.
class SoundComponent : public IComponent {
public:
	void evaluate(const EvalContext &, ClipState &) const override {}
};

// ---- Always Zoom ---------------------------------------------------------
// The RATE half of the pair Always Grow is the destination half of. Grow is
// told where to end up and works out its own pace from the clip's length; Zoom
// is told a pace and holds it for as long as the clip lasts. Both exist because
// both questions get asked -- "end up half again as big" and "drift in slowly,
// I'll decide the length later" -- and answering one with the other means doing
// arithmetic the component should be doing.
//
// Per second, like Always Rotate's degrees per second, so every "Always"
// component reads as a rate in the units of the thing it moves.
class AlwaysZoomComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		const double pctPerSec = ctx.f("percentPerSecond", 10.0);
		// Linear in the clip's OWN size: 10 means "a tenth of its original size
		// every second", so ten seconds at 10 is twice the size. Deliberately
		// not compounded. 1.1^t looks the same to the eye over a second or two
		// and turns a plausible-looking number into 2.6x over ten seconds,
		// which nobody predicts from the number they typed.
		const double factor = 1.0 + (pctPerSec / 100.0) * ctx.tSec();
		// A clip cannot be zoomed away to nothing: at -10%/s, a clip past ten
		// seconds would reach zero and then go negative, and a negative scale
		// is a mirror, not a zoom.
		io.xf.scale *= std::max(0.01, factor);
	}
};

// Each press follows the same schedule regardless of evaluation order.
constexpr int kMaxPresses = 100;
constexpr double kMaxZoomRampMs = 10000;
constexpr double kMaxZoomWaitMs = 60000;

class KeyPressZoomComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		const auto ms = [&ctx](const char *key, double fallback, double limit) {
			return qint64(std::llround(std::clamp(ctx.f(key, fallback), 0.0, limit)));
		};
		const qint64 delay = ms("delayMs", 0, kMaxZoomWaitMs);
		const qint64 elapsed = ctx.tMs - delay;
		if (elapsed < 0)
			return;
		const qint64 available = ctx.durMs - delay;
		const qint64 zoomIn = ms("zoomInMs", 80, kMaxZoomRampMs);
		const qint64 hold = ms("holdMs", 160, kMaxZoomWaitMs);
		const qint64 zoomOut = ms("zoomOutMs", 120, kMaxZoomRampMs);
		const qint64 gap = ms("gapMs", 400, kMaxZoomWaitMs);
		const bool steps = ctx.b("style");
		const qint64 pressLength = zoomIn + hold + (steps ? 0 : zoomOut);
		const qint64 cycle = pressLength + gap;
		const qint64 firstPressAndReturn = zoomIn + hold + zoomOut;
		if (available < firstPressAndReturn || (!steps && pressLength == 0))
			return;

		const qint64 thatFit = cycle > 0 ? 1 + (available - firstPressAndReturn) / cycle : 1;
		qint64 count = std::min(thatFit, ms("maxPresses", 3, kMaxPresses));
		if (count == 0)
			return;
		if (ctx.b("countMode"))
			count = 1 + qChecksum(ctx.instanceId.toUtf8()) % count;

		const qint64 lastPressEnd = (count - 1) * cycle + pressLength;
		double pressAmount;
		if (elapsed >= lastPressEnd) {
			// Cumulative zoom returns to the base scale once after the last hold.
			if (!steps || zoomOut == 0 || elapsed - lastPressEnd >= zoomOut)
				return;
			pressAmount = count * (1.0 - tlEaseAt(TlEase::EaseInOut, double(elapsed - lastPressEnd) / zoomOut));
		} else {
			const qint64 phase = elapsed % cycle;
			double progress = 1.0;
			if (phase < zoomIn)
				progress = tlEaseAt(TlEase::EaseInOut, double(phase) / zoomIn);
			else if (!steps && phase >= zoomIn + hold) {
				const qint64 returning = phase - zoomIn - hold;
				progress = returning < zoomOut ? 1.0 - tlEaseAt(TlEase::EaseInOut, double(returning) / zoomOut)
							       : 0.0;
			}
			// In step mode the previous presses still contribute during the gap.
			pressAmount = (steps ? elapsed / cycle : 0) + progress;
		}
		const double percent = steps ? ctx.f("stepPercent", 15.0) : ctx.f("punchPercent", 25.0);
		io.xf.scale *= 1.0 + pressAmount * std::clamp(percent, 0.0, 100.0) / 100.0;
	}
};

// ---- Blur ----------------------------------------------------------------
class BlurComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.frame || io.frame->isNull())
			return;
		const double amount = std::clamp(ctx.f("radius", 0.15), 0.0, 1.0);
		// Radius as a fraction of the shorter side, so a clip looks the same at
		// any render size — including the reduced-resolution preview. Same rule
		// the existing effects use.
		const int px = int(std::lround(amount * 0.08 *
					       std::min(io.frame->width(), io.frame->height())));
		if (px > 0)
			Spotlight::blurInPlace(*io.frame, px);
	}

	bool hasGpu() const override { return true; }
	bool evaluateGpu(const EvalContext &ctx, GpuFx &gpu) const override
	{
		const double amount = std::clamp(ctx.f("radius", 0.15), 0.0, 1.0);
		const QSize s = gpu.size();
		const int px = int(std::lround(amount * 0.08 * std::min(s.width(), s.height())));
		return px <= 0 || gpu.blur(px);
	}
};

// ---- Mask ----------------------------------------------------------------
// Cut the clip to a shape. Outside it becomes TRANSPARENT rather than dark, so
// whatever is on the tracks below shows through -- which is what makes
// picture-in-picture, shaped reveals and "show only this corner" work. The
// dimming version of the same idea is Inverse Selection, which is a clip of its
// own because it grades the whole composition rather than one layer.
//
// The shape is described in the CLIP's own space, not the canvas: a mask
// belongs to the thing it is cutting, so moving or zooming the clip carries it
// along instead of leaving the picture sliding around behind a fixed hole.
//
// The geometry comes from Spotlight::maskPath, so there is one description of
// what a rounded rectangle is in this program rather than two that can drift.
class MaskComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.frame || io.frame->isNull())
			return;
		QImage &frame = *io.frame;
		if (frame.format() != QImage::Format_RGBA8888)
			frame = frame.convertToFormat(QImage::Format_RGBA8888);

		SpotMask m;
		m.shape = spotShapeFromInt(int(std::lround(ctx.f("shape", 1.0))));
		SpotPose pose;
		pose.cx = ctx.f("centreX", 0.5);
		pose.cy = ctx.f("centreY", 0.5);
		pose.w = std::max(0.0, ctx.f("width", 0.5));
		pose.h = std::max(0.0, ctx.f("height", 0.5));
		pose.rotation = ctx.f("rotation", 0.0);
		pose.radius = std::clamp(ctx.f("corner", 0.15), 0.0, 0.5);
		const bool invert = ctx.b("invert", false);
		const double feather = std::clamp(ctx.f("feather", 0.02), 0.0, 1.0);

		// The coverage map: white where the clip survives, black where it does
		// not, at the frame's own size so the edge lands on the same pixels the
		// frame has.
		//
		// White-on-BLACK in a colour channel, not white-on-transparent in the
		// alpha one, because blurInPlace does not touch alpha at all -- it says
		// so itself, and feathering silently did nothing until that was read
		// rather than assumed. RGBA8888 for the same kind of reason: the blur
		// converts anything else to it, which would move the buffer out from
		// under the read below.
		QImage cover(frame.size(), QImage::Format_RGBA8888);
		cover.fill(Qt::black);
		{
			QPainter p(&cover);
			p.setRenderHint(QPainter::Antialiasing, true);
			p.setPen(Qt::NoPen);
			p.setBrush(Qt::white);
			p.drawPath(Spotlight::maskPath(m, pose, frame.size()));
		}
		// Feather as a fraction of the shorter side, the same rule the effects
		// use, so a mask looks the same at any render size -- including the
		// reduced-resolution preview.
		const int soft = int(std::lround(feather * 0.25 *
						 std::min(frame.width(), frame.height())));
		if (soft > 0)
			Spotlight::blurInPlace(cover, soft);

		// Multiply the frame's alpha by the coverage. Done by hand rather than
		// through QPainter's DestinationIn so the frame stays RGBA8888
		// throughout -- the composition modes want premultiplied ARGB, and
		// converting there and back costs two full passes per frame.
		const int w = frame.width(), h = frame.height();
		for (int y = 0; y < h; ++y) {
			uchar *row = frame.scanLine(y);
			const uchar *cov = cover.constScanLine(y);
			for (int x = 0; x < w; ++x) {
				// Red carries the coverage; the three colour channels are
				// identical here, since the map is only ever black or white.
				const int c = cov[x * 4 + 0];
				const int a = invert ? 255 - c : c;
				uchar &alpha = row[x * 4 + 3];
				alpha = uchar((int(alpha) * a + 127) / 255);
			}
		}
	}

	bool hasGpu() const override { return true; }
	// The shape is still drawn by QPainter (one antialiased fill, cheap), so
	// the edge is the CPU path's edge; the feathering blur and the alpha
	// multiply -- the expensive part -- run on the GPU.
	bool evaluateGpu(const EvalContext &ctx, GpuFx &gpu) const override
	{
		const QSize size = gpu.size();
		SpotMask m;
		m.shape = spotShapeFromInt(int(std::lround(ctx.f("shape", 1.0))));
		SpotPose pose;
		pose.cx = ctx.f("centreX", 0.5);
		pose.cy = ctx.f("centreY", 0.5);
		pose.w = std::max(0.0, ctx.f("width", 0.5));
		pose.h = std::max(0.0, ctx.f("height", 0.5));
		pose.rotation = ctx.f("rotation", 0.0);
		pose.radius = std::clamp(ctx.f("corner", 0.15), 0.0, 0.5);
		const bool invert = ctx.b("invert", false);
		const double feather = std::clamp(ctx.f("feather", 0.02), 0.0, 1.0);
		QImage cover(size, QImage::Format_RGBA8888);
		cover.fill(Qt::black);
		{
			QPainter p(&cover);
			p.setRenderHint(QPainter::Antialiasing, true);
			p.setPen(Qt::NoPen);
			p.setBrush(Qt::white);
			p.drawPath(Spotlight::maskPath(m, pose, size));
		}
		const int soft = int(std::lround(feather * 0.25 * std::min(size.width(), size.height())));
		return gpu.maskAlpha(cover, soft, invert);
	}
};

// ---- Transform -----------------------------------------------------------
// The pose every clip has. Unlike the others this one ASSIGNS rather than
// offsets, because it is not a modifier — it is where the clip is.
//
// Its values live in the clip's own fields, not in a ComponentInstance, and the
// compositor still seeds ClipState::xf from transformAt(). This type exists so
// the Inspector has a schema to render the pinned row from: one declaration of
// the labels, ranges and help, shared with every other component's row rather
// than hand-built a second time. Moving the storage is a separate job, because
// the keyframe editor, the preview drag and the project format are all built on
// those fields and none of that has to change for the panel to be unified.
class TransformComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		io.xf.posX = ctx.f("posX", io.xf.posX);
		io.xf.posY = ctx.f("posY", io.xf.posY);
		io.xf.scale = ctx.f("scale", io.xf.scale);
		io.xf.rotation = ctx.f("rotation", io.xf.rotation);
		io.xf.opacity = std::clamp(ctx.f("opacity", io.xf.opacity), 0.0, 1.0);
	}
};

// ---- The effect family ---------------------------------------------------
// One component per FxType, GENERATED from the table Effects already keeps
// rather than fifteen hand-written registrations. The names, ranges and
// defaults therefore cannot drift from the renderer's, and a new effect becomes
// a component by existing.
//
// Each one builds a one-off FxSpec and hands it to Effects::apply, so there is
// still exactly one implementation of Brightness in the program. This is a port
// of where an effect is CONFIGURED, not a reimplementation of what it does.
class FxComponent : public IComponent {
public:
	explicit FxComponent(FxType t) : type_(t) {}

	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.frame || io.frame->isNull())
			return;
		FxSpec spec;
		spec.type = type_;
		spec.enabled = true;
		for (const FxParamDef &d : fxParams(type_))
			spec.params.insert(QString::fromLatin1(d.key),
					   ctx.f(d.key, d.def));
		// tMs 0, not ctx.tMs: the component's own keyframes have already been
		// resolved into ctx.p, so letting FxSpec interpolate again would be a
		// second animation system fighting the first.
		Effects::apply(*io.frame, spec, 0);
	}

	bool hasGpu() const override { return true; }
	bool evaluateGpu(const EvalContext &ctx, GpuFx &gpu) const override
	{
		QMap<QString, double> params;
		for (const FxParamDef &d : fxParams(type_))
			params.insert(QString::fromLatin1(d.key), ctx.f(d.key, d.def));
		FxSpec spec;
		spec.type = type_;
		if (Effects::isNoOp(spec, params))
			return true; // changes nothing, on either side
		return gpu.fx(int(type_), params);
	}

private:
	FxType type_;
};

// "Hue shift" -> "harpia.fx.hueShift". Derived rather than listed so a new
// effect cannot be given an id in one place and forgotten in another.
QString fxComponentId(FxType t)
{
	const QString name = QString::fromLatin1(fxTypeName(t));
	QString camel;
	bool up = false;
	for (const QChar ch : name) {
		if (ch == QChar(' ')) {
			up = true;
			continue;
		}
		camel += up ? ch.toUpper() : (camel.isEmpty() ? ch.toLower() : ch);
		up = false;
	}
	return QStringLiteral("harpia.fx.") + camel;
}

} // namespace

QString effectComponentId(FxType t)
{
	return fxComponentId(t);
}

// Typing: a caption arrives a piece at a time.
//
// A SOURCE-stage component, and the first of its kind here: it does not move
// the clip or touch its pixels, it decides what the caption SAYS at this
// instant. The compositor draws ClipState::text rather than the stored string,
// so the words the user typed are never modified -- exactly as the Transform
// stage seeds `xf` from the pose and leaves the clip's own fields alone.
//
// The arithmetic is in TextTyping.hpp, pure and tested; this is the wiring.
class TextTypeComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.textValid || io.text.isEmpty())
			return; // not a caption: nothing to type
		// Fill the clip unless the user has taken the wheel. Keyframing
		// Progress is what "off" is for, and it is the reason this is a switch
		// rather than a magic value in Progress itself: a component cannot see
		// whether a property is keyed, and guessing from its value would make
		// "Progress 0" mean two different things.
		// With "Type in" set, the typing is done that many seconds into the
		// clip and the caption then holds, whole, for the rest of it -- a
		// caption on screen for twenty seconds should not spend all twenty
		// arriving. 0 spreads the typing across the whole clip, as before.
		double u;
		if (!ctx.b("fill", true)) {
			u = ctx.f("progress", 0.0);
		} else {
			const double typeSec = ctx.f("typeSec", 0.0);
			u = typeSec > 0.0 ? double(ctx.tMs) / (typeSec * 1000.0) : ctx.u();
		}
		const auto unit = RevealUnit(std::clamp(int(std::lround(ctx.f("unit", 0.0))), 0,
							kRevealUnitCount - 1));
		io.text = revealedText(io.text, u, unit);

		// The caret rides ON the string, so it lands wherever the last
		// character did without this component knowing anything about fonts,
		// line breaks or where the text was laid out.
		if (ctx.b("caret", true) && u < 1.0 &&
		    caretVisibleAt(ctx.tSec(), ctx.f("blink", 2.0)))
			io.caret = QStringLiteral("|");
	}
};

// Bullets: a list that arrives a point at a time.
//
// Typing's sibling, and deliberately not a mode inside it: Typing reveals ONE
// thought gradually, Bullets shows SEVERAL in turn, and the second needs a time
// per bullet rather than one progress across the clip. Those times live in the
// caption itself -- "[3.5] Setting the exposure" -- so cutting a line takes its
// cue with it, and re-ordering two bullets does not mean re-timing them.
//
// A caption with no cues is left exactly alone. That matters more than it
// looks: this component sits in the Text menu next to Typing, and a component
// that blanks the clip until you learn its syntax is one nobody adds twice.
// A generated subtitle, shown the way the speaker said it. The word timing
// comes in on ClipState::words; TextSubtitle.hpp decides what is on screen.
class TextSubtitleComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.textValid || io.text.isEmpty())
			return;
		const int mode = std::clamp(int(std::lround(ctx.f("mode", 0.0))), 0, kSubtitleModeCount - 1);
		const auto resolved = timedCaptionWords(io.text, io.words, ctx.durMs);
		const QVariant color = ctx.p.value(QStringLiteral("activeColor"));
		const QColor active = color.canConvert<QColor>() ? color.value<QColor>()
							     : QColor::fromRgba(QRgb(color.toUInt()));
		if (mode == int(SubtitleMode::HighlightCurrent) || mode == int(SubtitleMode::HighlightSpoken)) {
			// The complete visible-word clock is already needed by downstream
			// motion. Reuse it rather than parsing and reconciling this caption
			// a second time just to choose the word's colour.
			io.text = caption_animation::highlight(io.text, resolved, ctx.tMs,
				mode == int(SubtitleMode::HighlightSpoken),
				active.isValid() && color.isValid() ? active : QColor(255, 228, 94));
		} else {
			io.text = subtitleTextAt(io.text, io.words, ctx.tMs, SubtitleMode(mode), ctx.durMs);
		}
		// This is the frame's own state, never the stored clip: downstream
		// caption motion needs the complete phrase's clock after a reveal.
		io.words = resolved;
	}
};

class CaptionPopComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.textValid)
			return;
		io.xf.scale *= captionPopScaleAt(io.text, io.words, ctx.tMs, ctx.durMs,
			qint64(std::llround(ctx.f("durationMs", 120.0))), ctx.f("strength", 0.10));
	}
};

//
// The parsing is in TextBullets.hpp, pure and tested; this is the wiring.
class TextBulletsComponent : public IComponent {
public:
	void evaluate(const EvalContext &ctx, ClipState &io) const override
	{
		if (!io.textValid || io.text.isEmpty())
			return;
		if (!captionHasBulletCues(io.text))
			return; // an ordinary caption: not ours to touch
		io.text = bulletsAt(io.text, ctx.tMs, ctx.f("mode", 0.0) < 0.5);
	}
};

void registerBuiltinComponents(ComponentRegistry &reg)
{
	// Every effect, as a component. Inverse Selection is skipped: its settings
	// are a list of shapes rather than a handful of numbers, so it needs an
	// editor of its own and is ported separately.
	for (int i = 0; i < kFxTypeCount; ++i) {
		const FxType ft = FxType(i);
		if (ft == FxType::InverseSelection)
			continue;
		ComponentType t;
		t.id = fxComponentId(ft);
		t.displayName = QString::fromLatin1(fxTypeName(ft));
		t.category = QStringLiteral("Effect");
		t.stage = Stage::Pixel;
		for (const FxParamDef &d : fxParams(ft)) {
			PropDef p;
			p.key = QString::fromLatin1(d.key);
			p.label = QString::fromLatin1(d.label);
			p.type = PropType::Float;
			p.min = d.lo;
			p.max = d.hi;
			p.def = d.def;
			t.props.append(p);
		}
		t.help = QString::fromLatin1(fxHelp(ft));
		t.pointOp = fxIsPointOp(ft);
		t.make = [ft] { return std::unique_ptr<IComponent>(new FxComponent(ft)); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.transform");
		t.displayName = QStringLiteral("Transform");
		t.category = QStringLiteral("Transform");
		t.stage = Stage::Transform;
		t.addable = false; // every clip has one; a second would fight the first
		t.help = QStringLiteral("Where the clip sits on the canvas. Every clip has one.");
		t.props = {
			{QStringLiteral("scale"), QStringLiteral("Zoom"), PropType::Float, 0.05, 8.0,
			 1.0, true, QStringLiteral("1 fits the canvas; above that zooms in.")},
			{QStringLiteral("posX"), QStringLiteral("Position X"), PropType::Float, -1.0,
			 2.0, 0.5, true, QStringLiteral("0.5 is the middle of the canvas.")},
			{QStringLiteral("posY"), QStringLiteral("Position Y"), PropType::Float, -1.0,
			 2.0, 0.5, true, QStringLiteral("0.5 is the middle of the canvas.")},
			{QStringLiteral("rotation"), QStringLiteral("Rotation"), PropType::Float,
			 -360.0, 360.0, 0.0, true, QStringLiteral("Degrees clockwise.")},
			{QStringLiteral("opacity"), QStringLiteral("Opacity"), PropType::Float, 0.0,
			 1.0, 1.0, true, QString()},
		};
		// Reset used to be a button in the Inspector, sitting next to the
		// Transform section but owned by the window. It belongs to the
		// component: it knows what its own defaults are, and putting it here is
		// what proves an action can come from a component rather than from a
		// hand-placed widget.
		//
		// Writing every property explicitly rather than clearing the bag: an
		// empty bag means "no value set", which resolves to the same numbers
		// today but stops doing so the moment a property gains a keyframe.
		ComponentAction reset;
		reset.id = QStringLiteral("reset");
		reset.label = QStringLiteral("Reset transform");
		reset.help = QStringLiteral("Put the clip back to the middle at its natural size, "
					    "and clear its pose animation.");
		reset.run = [](PropBag &p) {
			p[QStringLiteral("scale")] = 1.0;
			p[QStringLiteral("posX")] = 0.5;
			p[QStringLiteral("posY")] = 0.5;
			p[QStringLiteral("rotation")] = 0.0;
			p[QStringLiteral("opacity")] = 1.0;
		};
		t.actions.append(reset);
		t.make = [] { return std::unique_ptr<IComponent>(new TransformComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.speed");
		t.displayName = QStringLiteral("Speed");
		t.category = QStringLiteral("Time");
		t.stage = Stage::Time;
		// Not addable, for the same reason Transform is not: every clip plays at
		// some rate, so it is a thing a clip IS rather than one it HAS. It is
		// pinned in the Inspector and backed by the clip's own speed field,
		// which is what makes the strip resize when you speed a clip up. A
		// second, addable Speed would be a different Speed — one that changes
		// which frame is sampled without changing the length — and two controls
		// with one name is worse than either.
		t.addable = false;
		t.help = QStringLiteral("How fast the clip plays. 2 is double speed, and its length "
					"on the timeline halves to match.");
		t.props = {{QStringLiteral("factor"), QStringLiteral("Factor"), PropType::Float, 0.1,
			    10.0, 1.0, true,
			    QStringLiteral("Above 1 is faster, below 1 is slower.")}};
		t.make = [] { return std::unique_ptr<IComponent>(new SpeedComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.textType");
		t.displayName = QStringLiteral("Typing");
		t.category = QStringLiteral("Text");
		t.stage = Stage::Source;
		// The first component that declares a clip kind. Everything else stays
		// at ClipKindAll, so no existing menu changes.
		t.clipKinds = ClipKindText;
		t.help = QStringLiteral(
			"Reveal the caption a piece at a time, like it is being typed. Type in "
			"says how many seconds the typing takes (0 = the whole clip); turn Fill "
			"off to drive it with Progress keyframes instead.");
		t.props = {
			{QStringLiteral("unit"), QStringLiteral("Reveal by"), PropType::Choice, 0.0,
			 double(kRevealUnitCount - 1), 0.0, true,
			 QStringLiteral("Word by word reads better than letter by letter for a "
					"subtitle; lines suit lyrics."),
			 {QStringLiteral("Characters"), QStringLiteral("Words"),
			  QStringLiteral("Lines")}},
			{QStringLiteral("fill"), QStringLiteral("Fill the clip"), PropType::Bool, 0.0,
			 1.0, 1.0, true,
			 QStringLiteral("Type automatically from the clip's start. Off means Progress decides.")},
			{QStringLiteral("typeSec"), QStringLiteral("Type in (s)"), PropType::Float, 0.0,
			 30.0, 0.0, true,
			 QStringLiteral("Seconds the typing takes, from the clip's first frame; the "
					"caption then stays whole. 0 spreads it across the whole clip.")},
			{QStringLiteral("progress"), QStringLiteral("Progress"), PropType::Float, 0.0,
			 1.0, 0.0, true,
			 QStringLiteral("How much is revealed, 0 to 1. Keyframe it to pause "
					"mid-sentence.")},
			{QStringLiteral("caret"), QStringLiteral("Cursor"), PropType::Bool, 0.0, 1.0,
			 1.0, true, QStringLiteral("Draw a caret after the last character typed.")},
			{QStringLiteral("blink"), QStringLiteral("Blink / second"), PropType::Float,
			 0.0, 8.0, 2.0, true,
			 QStringLiteral("0 keeps the caret steady instead of blinking.")}};
		t.make = [] { return std::unique_ptr<IComponent>(new TextTypeComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.textBullets");
		t.displayName = QStringLiteral("Bullets");
		t.category = QStringLiteral("Text");
		t.stage = Stage::Source;
		t.clipKinds = ClipKindText;
		t.help = QStringLiteral(
			"Show the lines of the caption on cue. Put the time in seconds at the "
			"start of a line:\n\n    [0]   Framing the shot\n    [3.5] Setting the "
			"exposure\n    [7]   Rolling\n\nThe marker is removed before the caption "
			"is drawn. A line with no marker appears with the one above it.");
		t.props = {{QStringLiteral("mode"), QStringLiteral("Then"), PropType::Choice, 0.0, 1.0,
			    0.0, true,
			    QStringLiteral("Build up leaves the earlier points on screen; one at a "
					   "time replaces them."),
			    {QStringLiteral("Build up"), QStringLiteral("One at a time")}}};
		t.make = [] { return std::unique_ptr<IComponent>(new TextBulletsComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.subtitle");
		t.displayName = QStringLiteral("Subtitle");
		t.category = QStringLiteral("Text");
		t.stage = Stage::Source;
		t.clipKinds = ClipKindText;
		t.help = QStringLiteral(
			"How a generated subtitle appears: the whole phrase at once, one word at a "
			"time, building up, or highlighting the words as they are spoken. Uses the "
			"spoken times the transcription gave each word. Fix a typo in the caption "
			"and the timing is kept; rewrite it and the words are paced evenly. "
			"Existing inline word colours remain editable.");
		t.props = {{QStringLiteral("mode"), QStringLiteral("Show"), PropType::Choice, 0.0,
			    double(kSubtitleModeCount - 1), 0.0, true,
			    QStringLiteral("One word at a time reads like the speaker; building up "
					   "keeps the phrase for re-reading."),
			    {QStringLiteral("Whole phrase"), QStringLiteral("One word at a time"),
			     QStringLiteral("Build up word by word"), QStringLiteral("Highlight current word"),
			     QStringLiteral("Highlight spoken words")}},
			   {QStringLiteral("activeColor"), QStringLiteral("Highlight colour"), PropType::Color,
			    0.0, double(0xffffffffu), double(0xffffe45eu), true,
			    QStringLiteral("Colour of the current or already spoken words. Other words keep their own colour.")}};
		t.make = [] { return std::unique_ptr<IComponent>(new TextSubtitleComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.captionPop");
		t.displayName = QStringLiteral("Caption Pop");
		t.category = QStringLiteral("Text");
		t.stage = Stage::Transform;
		t.clipKinds = ClipKindText;
		t.help = QStringLiteral("A subtle zoom pulse as each word begins. Uses spoken word times, or even pacing "
					"for hand-typed captions. Combines with the caption's own position, zoom and keyframes.");
		t.props = {
			{QStringLiteral("durationMs"), QStringLiteral("Pop duration (ms)"), PropType::Int,
			 40.0, 500.0, 120.0, true, QStringLiteral("How quickly each word's pulse settles. Shorter gaps finish the pulse sooner.")},
			{QStringLiteral("strength"), QStringLiteral("Pop amount"), PropType::Float,
			 0.0, 0.5, 0.10, true, QStringLiteral("Extra zoom at the peak: 0.10 is a subtle ten percent pulse.")},
		};
		t.make = [] { return std::unique_ptr<IComponent>(new CaptionPopComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.alwaysRotate");
		t.displayName = QStringLiteral("Always Rotate");
		// Motion, with the rest of the family. Transform is now what it says on
		// the tin -- the static pose -- and everything that moves a clip over
		// time is in one menu, next to the Pulse script that named the category.
		t.category = QStringLiteral("Motion");
		t.stage = Stage::Transform;
		t.help = QStringLiteral("Spin the clip continuously. Adds to whatever rotation the "
					"clip already has.");
		t.props = {{QStringLiteral("degreesPerSecond"), QStringLiteral("Degrees / second"),
			    PropType::Float, -720.0, 720.0, 90.0, true,
			    QStringLiteral("Negative turns anticlockwise.")}};
		t.make = [] { return std::unique_ptr<IComponent>(new AlwaysRotateComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.alwaysGrow");
		t.displayName = QStringLiteral("Always Grow");
		// Motion, not Transform: this was asked for as "a component for motion",
		// and Motion is a category that already exists -- the bundled Pulse
		// script declares it. Filing it under Transform put it in a different
		// menu from its own family, which is exactly where it was not found.
		t.category = QStringLiteral("Motion");
		t.stage = Stage::Transform;
		t.help = QStringLiteral("Grow the clip steadily, reaching its final size on the "
					"last frame. Multiplies whatever size the clip already "
					"has, so it composes with the clip's own scale.");
		t.props = {
			{QStringLiteral("endScale"), QStringLiteral("Final size"), PropType::Float,
			 0.0, 10.0, 1.5, true,
			 QStringLiteral("A multiple of the clip's own size, reached on its last "
					"frame. 1 is unchanged, 2 is twice as big, 0.5 shrinks "
					"by half. The clip is at its own size on the first "
					"frame whatever this says.")},
			// An Int, like Mask's shape and for the same reason: it lands on
			// whole numbers between keys, so animating it steps cleanly from
			// one curve to the next rather than resolving to half an ease.
			{QStringLiteral("ease"), QStringLiteral("Ease"), PropType::Int, 0.0, 3.0,
			 0.0, true,
			 QStringLiteral("How the growth is paced: 0 linear, 1 ease in, 2 ease "
					"out, 3 ease in-out.")},
		};
		t.make = [] { return std::unique_ptr<IComponent>(new AlwaysGrowComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.sound");
		t.displayName = QStringLiteral("Sound");
		t.category = QStringLiteral("Audio");
		t.stage = Stage::Audio;
		t.help = QStringLiteral("Play a sound when this clip appears, and optionally when it "
					"goes. The sounds are placed on the Sounds lane and follow the clip "
					"when it moves.");
		auto hiddenInt = [](const char *key) {
			PropDef d{QString::fromLatin1(key), QString::fromLatin1(key), PropType::Int, 0.0, 1e9, 0.0, false};
			d.hidden = true;
			return d;
		};
		t.props = {
			hiddenInt("inSound"),
			{QStringLiteral("inOffsetMs"), QStringLiteral("In offset (ms)"), PropType::Int, -5000.0,
			 5000.0, 0.0, false,
			 QStringLiteral("Move the In sound: negative plays it before the clip starts.")},
			{QStringLiteral("inVolume"), QStringLiteral("In volume (%)"), PropType::Int, 0.0, 200.0,
			 100.0, false, QStringLiteral("100 is the sound as it is.")},
			{QStringLiteral("outOn"), QStringLiteral("Out sound"), PropType::Bool, 0.0, 1.0, 0.0, false,
			 QStringLiteral("Also play a sound when the clip goes.")},
			hiddenInt("outSound"),
			{QStringLiteral("outOffsetMs"), QStringLiteral("Out offset (ms)"), PropType::Int, -5000.0,
			 5000.0, 0.0, false,
			 QStringLiteral("Move the Out sound: negative plays it before the clip ends.")},
			{QStringLiteral("outVolume"), QStringLiteral("Out volume (%)"), PropType::Int, 0.0, 200.0,
			 100.0, false, QStringLiteral("100 is the sound as it is.")},
			{QStringLiteral("alignSlide"), QStringLiteral("Match Slide timing"), PropType::Bool, 0.0,
			 1.0, 1.0, false,
			 QStringLiteral("With a Slide to Position that slides out on this clip, the Out sound "
					"plays when the slide out starts, not at the very end.")},
		};
		// The window answers these (a file picker and the speakers are its
		// business); `run` is empty on purpose.
		t.actions = {
			{QStringLiteral("pickIn"), QStringLiteral("In sound\u2026"), QStringLiteral("Choose the sound played when the clip appears."), {}},
			{QStringLiteral("playIn"), QStringLiteral("\u25B6 In"), QStringLiteral("Hear the In sound."), {}},
			{QStringLiteral("pickOut"), QStringLiteral("Out sound\u2026"), QStringLiteral("Choose the sound played when the clip goes."), {}},
			{QStringLiteral("playOut"), QStringLiteral("\u25B6 Out"), QStringLiteral("Hear the Out sound."), {}},
		};
		t.make = [] { return std::unique_ptr<IComponent>(new SoundComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.slide");
		t.displayName = QStringLiteral("Slide to Position");
		t.category = QStringLiteral("Motion");
		t.stage = Stage::Transform;
		t.help = QStringLiteral("Slide in from an edge of the picture and settle at the clip's own "
					"position. Turn on Slide out to leave through an edge at the end.");
		QStringList outChoices{QStringLiteral("Back the way it came")};
		outChoices << slideEdgeNames();
		t.props = {
			{QStringLiteral("from"), QStringLiteral("Slide in from"), PropType::Choice, 0.0,
			 double(kSlideEdgeCount - 1), 0.0, false,
			 QStringLiteral("The edge it starts beyond. It starts fully outside the picture, "
					"however big the clip is."),
			 slideEdgeNames()},
			{QStringLiteral("durationMs"), QStringLiteral("Duration (ms)"), PropType::Int, 0.0,
			 10000.0, 500.0, false,
			 QStringLiteral("How long the slide takes. Slide out takes the same time, ending on "
					"the clip's last frame. On a clip too short for both, each gets half.")},
			{QStringLiteral("curve"), QStringLiteral("Curve"), PropType::Choice, 0.0,
			 double(kSlideCurveCount - 1), 2.0, false,
			 QStringLiteral("How it moves. Ease out settles gently; Back overshoots and comes "
					"back; Bounce lands and bounces; Elastic springs."),
			 slideCurveNames()},
			{QStringLiteral("slideOut"), QStringLiteral("Slide out"), PropType::Bool, 0.0, 1.0,
			 0.0, false,
			 QStringLiteral("Leave the picture at the end, on the same curve played backwards.")},
			{QStringLiteral("outTo"), QStringLiteral("Slide out to"), PropType::Choice, 0.0,
			 double(kSlideEdgeCount), 0.0, false,
			 QStringLiteral("The edge it leaves by. Only used with Slide out on."), outChoices},
		};
		t.clipKinds = ClipKindVideo | ClipKindText | ClipKindImage;
		t.make = [] { return std::unique_ptr<IComponent>(new SlideToPositionComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.alwaysZoom");
		t.displayName = QStringLiteral("Always Zoom");
		t.category = QStringLiteral("Motion");
		t.stage = Stage::Transform;
		t.help = QStringLiteral("Zoom the clip continuously, at a steady rate for as long "
					"as the clip lasts. Multiplies whatever size the clip "
					"already has, so it composes with the clip's own scale.");
		t.props = {{QStringLiteral("percentPerSecond"), QStringLiteral("Zoom % / second"),
			    PropType::Float, -50.0, 200.0, 10.0, true,
			    QStringLiteral("A percentage of the clip's own size, added every "
					   "second. 10 makes it twice its size after ten "
					   "seconds. Negative zooms out.")}};
		t.make = [] { return std::unique_ptr<IComponent>(new AlwaysZoomComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QString::fromLatin1(kKeyPressZoomId);
		t.displayName = QStringLiteral("Key Press Zoom");
		t.category = QStringLiteral("Motion");
		t.stage = Stage::Transform;
		t.clipKinds = ClipKindVideo | ClipKindImage | ClipKindText;
		t.help = QStringLiteral("Simulate repeated zoom key presses. The zoom follows the clip's own position and scale.");
		t.props = {
			{QStringLiteral("style"), QStringLiteral("Zoom style"), PropType::Choice, 0, 1, 0, false,
			 QStringLiteral("Punch returns to the starting scale after each press. Step adds zoom with each press and returns after the last hold."),
			 {QStringLiteral("Punch"), QStringLiteral("Step")}},
			{QStringLiteral("punchPercent"), QStringLiteral("Punch zoom (%)"), PropType::Float, 0, 100, 25, false,
			 QStringLiteral("In Punch mode, 25 makes the clip 25% larger during each hold.")},
			{QStringLiteral("stepPercent"), QStringLiteral("Step zoom (%)"), PropType::Float, 0, 100, 15, false,
			 QStringLiteral("In Step mode, add this percentage of the starting scale on each press.")},
			{QStringLiteral("delayMs"), QStringLiteral("First press delay (ms)"), PropType::Int, 0, kMaxZoomWaitMs, 0, false,
			 QStringLiteral("Wait this long from the start of the clip before the first press.")},
			{QStringLiteral("zoomInMs"), QStringLiteral("Zoom in (ms)"), PropType::Int, 0, kMaxZoomRampMs, 80, false,
			 QStringLiteral("Time to reach the new zoom level on each press. Use 0 for an instant jump.")},
			{QStringLiteral("holdMs"), QStringLiteral("Hold (ms)"), PropType::Int, 0, kMaxZoomWaitMs, 160, false,
			 QStringLiteral("Time to hold each press at its full zoom.")},
			{QStringLiteral("zoomOutMs"), QStringLiteral("Zoom out (ms)"), PropType::Int, 0, kMaxZoomRampMs, 120, false,
			 QStringLiteral("Time to return to the starting scale after each Punch or the final Step. Use 0 for an instant return.")},
			{QStringLiteral("gapMs"), QStringLiteral("Gap (ms)"), PropType::Int, 0, kMaxZoomWaitMs, 400, false,
			 QStringLiteral("Wait between presses, after the zoom-out in Punch mode or after the hold in Step mode.")},
			{QStringLiteral("countMode"), QStringLiteral("Count mode"), PropType::Choice, 0, 1, 0, false,
			 QStringLiteral("Fixed uses as many presses as fit up to the maximum. Random picks a count from 1 up to that limit and keeps it stable."),
			 {QStringLiteral("Fixed"), QStringLiteral("Random")}},
			{QStringLiteral("maxPresses"), QStringLiteral("Maximum presses"), PropType::Int, 1, kMaxPresses, 3, false,
			 QStringLiteral("Limit how many presses a clip can play. The full sequence, including the return, must fit in the clip.")},
		};
		t.make = [] { return std::unique_ptr<IComponent>(new KeyPressZoomComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.blur");
		t.displayName = QStringLiteral("Blur");
		t.category = QStringLiteral("Pixel");
		t.stage = Stage::Pixel;
		t.help = QStringLiteral("Soften the picture.");
		t.props = {{QStringLiteral("radius"), QStringLiteral("Radius"), PropType::Float, 0.0,
			    1.0, 0.15, true,
			    QStringLiteral("As a fraction of the frame's shorter side, so it "
					   "looks the same at any render size.")}};
		t.make = [] { return std::unique_ptr<IComponent>(new BlurComponent); };
		reg.add(t);
	}
	{
		ComponentType t;
		t.id = QStringLiteral("harpia.mask");
		t.displayName = QStringLiteral("Mask");
		t.category = QStringLiteral("Pixel");
		t.stage = Stage::Pixel;
		t.help = QStringLiteral(
			"Cut the clip to a shape. Everything outside becomes transparent, so the "
			"tracks below show through. The shape is in the clip's own space, so it "
			"moves and zooms with the clip.");
		t.props = {
			// Keyframeable, like everything else. An Int lands on whole
			// numbers between keys, so animating this steps cleanly from one
			// shape to the next rather than resolving to half a shape.
			{QStringLiteral("shape"), QStringLiteral("Shape"), PropType::Int, 0.0, 3.0,
			 1.0, true,
			 QStringLiteral("0 rectangle, 1 rounded rectangle, 2 circle, 3 ellipse.")},
			{QStringLiteral("centreX"), QStringLiteral("Centre X"), PropType::Float, -0.5,
			 1.5, 0.5, true, QStringLiteral("0.5 is the middle of the clip.")},
			{QStringLiteral("centreY"), QStringLiteral("Centre Y"), PropType::Float, -0.5,
			 1.5, 0.5, true, QStringLiteral("0.5 is the middle of the clip.")},
			{QStringLiteral("width"), QStringLiteral("Width"), PropType::Float, 0.0, 2.0,
			 0.5, true, QStringLiteral("As a fraction of the clip's width. A circle "
						   "takes its size from this alone.")},
			{QStringLiteral("height"), QStringLiteral("Height"), PropType::Float, 0.0,
			 2.0, 0.5, true, QStringLiteral("As a fraction of the clip's height.")},
			{QStringLiteral("rotation"), QStringLiteral("Rotation"), PropType::Float,
			 -180.0, 180.0, 0.0, true, QStringLiteral("Degrees clockwise, about the "
								  "shape's own centre.")},
			{QStringLiteral("corner"), QStringLiteral("Corner radius"), PropType::Float,
			 0.0, 0.5, 0.15, true,
			 QStringLiteral("Rounded rectangle only, as a fraction of the shorter side.")},
			{QStringLiteral("feather"), QStringLiteral("Feather"), PropType::Float, 0.0,
			 1.0, 0.02, true, QStringLiteral("Soften the edge. 0 is a hard cut.")},
			// A Bool holds between its keys rather than interpolating, so
			// keying this switches the cut at the key and not halfway to it.
			{QStringLiteral("invert"), QStringLiteral("Invert"), PropType::Bool, 0.0, 1.0,
			 0.0, true,
			 QStringLiteral("Cut the shape OUT of the clip instead of keeping it.")},
		};
		// Not a point op: a feathered edge reads its neighbours through the blur,
		// and the coverage map is built from the whole frame's geometry either
		// way. Handing this a sub-rect would move the shape.
		t.make = [] { return std::unique_ptr<IComponent>(new MaskComponent); };
		reg.add(t);
	}
}

} // namespace harpia
