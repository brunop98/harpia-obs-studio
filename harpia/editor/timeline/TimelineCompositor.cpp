#include "TimelineCompositor.hpp"

#include "../StillWeight.hpp"

#include "EffectClip.hpp"
#include "Transitions.hpp"
#include "../component/ComponentRegistry.hpp"
#include "../component/ComponentStack.hpp"
#include "../component/ComponentEnvelope.hpp"
#include "Spotlight.hpp"
#include "RichText.hpp"
#include "Emoji.hpp"

#include "../script/TransformScript.hpp"

#include <QFont>
#include <QFontMetricsF>
#include <QLineF>
#include <QPainter>
#include <QTransform>
#include <QPainterPath>
#include <QPainterPathStroker>
#include <QPolygonF>
#include <QHash>
#include <QStringList>

#include <algorithm>
#include <cmath>

namespace harpia {

namespace {

// Text is authored against a 1080-tall canvas so a caption keeps its relative
// size when the output resolution changes.
constexpr double kTextRefHeight = 1080.0;

// Everything about a caption is authored against a 1080-tall canvas and scaled
// by this on the way out — the font, and (so they stay in proportion with it)
// the background's padding and corner radius.
double textScale(QSize canvas)
{
	return canvas.height() > 0 ? double(canvas.height()) / kTextRefHeight : 1.0;
}

QFont buildFont(const TlText &t, QSize canvas)
{
	QFont f;
	if (!t.fontFamily.isEmpty())
		f.setFamily(t.fontFamily);
	f.setPixelSize(std::max(4, int(std::llround(t.fontPx * textScale(canvas)))));
	f.setBold(t.bold);
	f.setItalic(t.italic);
	return f;
}

// Building a text path means shaping every glyph into outlines, and the outline
// pass runs a QPainterPathStroker over the result — easily the most expensive
// thing in a frame containing a caption, and it produced an identical path on
// every frame. Cache both against everything they depend on. A caption's style
// changes at human speed, so a handful of entries covers any real timeline.
struct TextPathKey {
	QString text, family;
	int px = 0, align = 0, canvasH = 0, canvasW = 0;
	bool bold = false, italic = false;

	bool operator==(const TextPathKey &o) const
	{
		return text == o.text && family == o.family && px == o.px && align == o.align &&
		       canvasH == o.canvasH && canvasW == o.canvasW && bold == o.bold && italic == o.italic;
	}
};

size_t qHash(const TextPathKey &k, size_t seed = 0)
{
	return qHashMulti(seed, k.text, k.family, k.px, k.align, k.canvasH, k.canvasW, k.bold, k.italic);
}

struct CachedText {
	QPainterPath path;
	QRectF block;
	QVector<QRectF> lines; // aligned line bands, including glyph/emoji overhangs
	double strokeWidth = -1.0; // what `stroke` was built for (<0 = not built)
	QPainterPath stroke;

	// Rich text (tags in the caption): `path` is still every glyph, for the
	// outline and the bounds; the glyphs are FILLED from these, one path per
	// colour, and the highlights go behind them.
	bool rich = false;
	struct Fill {
		QPainterPath path;
		QColor color; // invalid = the caption's own colour
		int alpha = -1;
	};
	QVector<Fill> fills;
	QVector<QPair<QRectF, QColor>> marks;
	// Colour emoji (see Emoji.hpp): not in the paths, drawn as pictures in
	// these squares after the text, in the caption's space.
	QVector<QPair<QRectF, QString>> emoji;
	struct Background {
		double padX = 0.0, padY = 0.0, radius = 0.0;
		QPainterPath path;
	};
	QVector<Background> backgrounds; // a few padding/radius variants share the same shaped text
};

// Round the outline of the UNION, including the inside corners of a step.
// Filling separate rounded rectangles would darken their overlapping padding
// when the background is translucent, and leave sharp notches between lines.
QPainterPath roundedLineBands(const QVector<QRectF> &lines, double padX, double padY, double radius)
{
	QPainterPath bands;
	bands.setFillRule(Qt::WindingFill);
	for (const QRectF &line : lines)
		bands.addRect(line.adjusted(-padX, -padY, padX, padY));
	const QPainterPath joined = bands.simplified();
	if (radius <= 0.01)
		return joined;
	QPainterPath rounded;
	rounded.setFillRule(Qt::OddEvenFill); // simplified() uses odd/even subpaths, including holes
	constexpr double arc = 0.5522847498307936; // circular quarter-corner cubic
	for (QPolygonF polygon : joined.toSubpathPolygons()) {
		if (polygon.size() > 1 && polygon.first() == polygon.last())
			polygon.removeLast();
		QVector<QPointF> points;
		for (const QPointF point : polygon)
			if (points.isEmpty() || QLineF(points.last(), point).length() > 1e-7)
				points.push_back(point);
		if (points.size() > 1 && QLineF(points.first(), points.last()).length() < 1e-7)
			points.removeLast();
		QVector<QPointF> corners;
		for (int i = 0; i < points.size(); ++i) {
			const QPointF before = points[i] - points[(i + points.size() - 1) % points.size()];
			const QPointF after = points[(i + 1) % points.size()] - points[i];
			if (std::abs(before.x() * after.y() - before.y() * after.x()) > 1e-7 ||
			    QPointF::dotProduct(before, after) < 0.0)
				corners.push_back(points[i]);
		}
		if (corners.size() < 3)
			continue;
		for (int i = 0; i < corners.size(); ++i) {
			const QPointF corner = corners[i];
			const QPointF incoming = corners[(i + corners.size() - 1) % corners.size()] - corner;
			const QPointF outgoing = corners[(i + 1) % corners.size()] - corner;
			const double inLength = std::hypot(incoming.x(), incoming.y());
			const double outLength = std::hypot(outgoing.x(), outgoing.y());
			const double trim = std::min({radius, inLength / 2.0, outLength / 2.0});
			const QPointF entry = corner + incoming * (trim / inLength);
			const QPointF exit = corner + outgoing * (trim / outLength);
			if (i == 0)
				rounded.moveTo(entry);
			else
				rounded.lineTo(entry);
			rounded.cubicTo(entry + (corner - entry) * arc, exit + (corner - exit) * arc, exit);
		}
		rounded.closeSubpath();
	}
	return rounded;
}

const QPainterPath &fittedBackground(CachedText &text, double padX, double padY, double radius)
{
	for (const CachedText::Background &background : text.backgrounds)
		if (background.padX == padX && background.padY == padY && background.radius == radius)
			return background.path;
	// A user can sweep padding and radius through many values. Keep derivative
	// geometry bounded while avoiding a new union on every animated frame.
	if (text.backgrounds.size() >= 64)
		text.backgrounds.clear();
	text.backgrounds.push_back({padX, padY, radius, roundedLineBands(text.lines, padX, padY, radius)});
	return text.backgrounds.last().path;
}

// The lines as DRAWN -- the case style applied here, at the one point the words
// become geometry, so the path, the block measurement and therefore the
// background box and the selection outline all agree without any of them having
// to know the style exists.
QStringList textLines(const TlText &t)
{
	QStringList lines = tlDisplayText(t).split(QLatin1Char('\n'));
	if (lines.isEmpty())
		lines << QString();
	return lines;
}

// A caption wider than the picture is a caption you cannot read: the ends are
// off screen. So a line that would be wider than this share of the canvas is
// broken at a space and carries on below. Typed line breaks are kept; a single
// word wider than the limit stays whole (breaking inside a word is worse than
// a long line).
constexpr double kWrapShare = 0.92;

QStringList wrapLines(const QStringList &lines, const QFont &f, double maxW)
{
	if (maxW <= 0.0)
		return lines;
	QStringList out;
	for (const QString &line : lines) {
		if (emoji::width(f, line) <= maxW) {
			out << line;
			continue;
		}
		QString cur;
		for (const QString &word : line.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
			const QString tryLine = cur.isEmpty() ? word : cur + QLatin1Char(' ') + word;
			if (!cur.isEmpty() && emoji::width(f, tryLine) > maxW) {
				out << cur;
				cur = word;
			} else {
				cur = tryLine;
			}
		}
		out << cur; // the last piece; "" for a line that was only spaces
	}
	return out;
}

// Lay the (possibly multi-line) text out as a path centred on the origin, and
// report the block's bounding box. `wrapW` is the widest a line may be before
// it is broken (0 = never). Emoji are left out of the path and listed in
// `emojiOut`, each with the square it is drawn in.
QPainterPath buildTextPath(const TlText &t, const QFont &f, double wrapW, QRectF *blockOut,
			   QVector<QPair<QRectF, QString>> *emojiOut, QVector<QRectF> *lineRects)
{
	const QFontMetricsF fm(f);
	const QStringList lines = wrapLines(textLines(t), f, wrapW);
	const double lineH = fm.height();
	double maxW = 0.0;
	for (const QString &l : lines)
		maxW = std::max(maxW, emoji::width(f, l));
	const double blockH = lineH * lines.size();

	QPainterPath path;
	double y = -blockH / 2.0 + fm.ascent();
	for (const QString &l : lines) {
		const double w = emoji::width(f, l);
		double x = -maxW / 2.0;            // left
		if (t.align == 1)                  // centre
			x = -w / 2.0;
		else if (t.align == 2)             // right
			x = maxW / 2.0 - w;
		QRectF line(x, y - fm.ascent(), w, lineH);
		for (const emoji::Piece &pc : emoji::split(l)) {
			if (pc.isEmoji()) {
				line = line.united(emoji::square(f, x, y));
				if (emojiOut)
					emojiOut->push_back({emoji::square(f, x, y), pc.key});
				x += emoji::advance(f);
			} else {
				line = line.united(fm.boundingRect(pc.text).translated(x, y));
				path.addText(QPointF(x, y), f, pc.text);
				x += fm.horizontalAdvance(pc.text);
			}
		}
		if (lineRects && !l.trimmed().isEmpty())
			lineRects->push_back(line);
		y += lineH;
	}
	if (blockOut)
		*blockOut = QRectF(-maxW / 2.0, -blockH / 2.0, maxW, blockH);
	return path;
}

// Rich text: the same layout rules as buildTextPath -- lines centred as a block,
// aligned within it, wrapped at a space past `wrapW` -- but each run with its
// own font, colour and decorations. Words are measured run by run, so a word
// that changes style halfway through still wraps as one word.
void buildRichText(const TlText &t, const QFont &base, QSize canvas, double wrapW, CachedText &ct)
{
	using namespace rich_text;
	const double k = textScale(canvas);
	const QVector<Line> lines = parse(tlDisplayText(t), t.fontPx);
	bool styled = false;
	for (const Line &line : lines)
		for (const Run &run : line)
			styled = styled || run.style != Style();
	if (!styled) {
		// Empty formatting tags and bare line breaks must retain the plain
		// layout's shaping and kerning. Shaping each word separately below
		// can shift fractional advances even though no style changed.
		TlText plain = t;
		plain.text = plainText(tlDisplayText(t));
		plain.textCase = TlCaseAsTyped; // the displayed text was already cased
		ct.path = buildTextPath(plain, base, wrapW, &ct.block, &ct.emoji, &ct.lines);
		return;
	}
	const auto fontFor = [&](const Style &st) {
		QFont f = base;
		if (st.sizePx > 0)
			f.setPixelSize(std::max(4, int(std::llround(st.sizePx * k))));
		if (st.bold)
			f.setBold(true);
		if (st.italic)
			f.setItalic(true);
		return f;
	};
	struct Tok {
		QString text;
		Style st;
		QFont font;
		double w = 0.0;
		bool space = false;
	};
	using TokLine = QVector<Tok>;
	const auto widthOf = [](const TokLine &l) {
		double w = 0.0;
		for (const Tok &x : l)
			w += x.w;
		return w;
	};

	QVector<TokLine> laid;
	for (const Line &line : lines) {
		TokLine toks;
		for (const Run &r : line) {
			const QFont f = fontFor(r.style);
			const QFontMetricsF fm(f);
			for (int i = 0; i < r.text.size();) {
				const bool sp = r.text.at(i) == QLatin1Char(' ');
				int j = i;
				while (j < r.text.size() && (r.text.at(j) == QLatin1Char(' ')) == sp)
					++j;
				Tok tk;
				tk.text = r.text.mid(i, j - i);
				tk.st = r.style;
				tk.font = f;
				tk.w = emoji::width(f, tk.text);
				tk.space = sp;
				toks.push_back(tk);
				i = j;
			}
		}
		if (wrapW <= 0.0 || widthOf(toks) <= wrapW) {
			laid.push_back(toks);
			continue;
		}
		// Words: the spaces before them, then the pieces up to the next space.
		struct Word {
			TokLine lead, body;
		};
		QVector<Word> words;
		for (int i = 0; i < toks.size();) {
			Word w;
			while (i < toks.size() && toks[i].space)
				w.lead.push_back(toks[i++]);
			while (i < toks.size() && !toks[i].space)
				w.body.push_back(toks[i++]);
			words.push_back(w);
		}
		TokLine cur;
		for (int wi = 0; wi < words.size(); ++wi) {
			const Word &w = words[wi];
			if (cur.isEmpty()) {
				if (wi == 0)
					cur += w.lead; // the line's own indent
				cur += w.body;
				continue;
			}
			if (!w.body.isEmpty() && widthOf(cur) + widthOf(w.lead) + widthOf(w.body) > wrapW) {
				laid.push_back(cur);
				cur = w.body; // the spaces at a break go
			} else {
				cur += w.lead;
				cur += w.body;
			}
		}
		laid.push_back(cur);
	}

	const QFontMetricsF baseFm(base);
	struct Metrics {
		double w = 0.0, ascent = 0.0, height = 0.0;
	};
	QVector<Metrics> ms;
	double maxW = 0.0, blockH = 0.0;
	for (const TokLine &l : laid) {
		Metrics m;
		m.w = widthOf(l);
		double descent = 0.0;
		for (const Tok &x : l) {
			const QFontMetricsF fm(x.font);
			m.ascent = std::max(m.ascent, fm.ascent());
			descent = std::max(descent, fm.height() - fm.ascent());
		}
		if (l.isEmpty()) { // an empty line is as tall as the caption's own font
			m.ascent = baseFm.ascent();
			descent = baseFm.height() - baseFm.ascent();
		}
		m.height = m.ascent + descent;
		maxW = std::max(maxW, m.w);
		blockH += m.height;
		ms.push_back(m);
	}

	ct.rich = true;
	ct.fills.clear();
	ct.marks.clear();
	ct.emoji.clear();
	const auto fillFor = [&ct](const Style &st) -> QPainterPath & {
		for (CachedText::Fill &f : ct.fills)
			if (f.color == st.color && f.alpha == st.alpha)
				return f.path;
		CachedText::Fill f;
		f.color = st.color;
		f.alpha = st.alpha;
		ct.fills.push_back(f);
		return ct.fills.last().path;
	};
	double top = -blockH / 2.0;
	for (int li = 0; li < laid.size(); ++li) {
		const Metrics &m = ms[li];
		double x = -maxW / 2.0; // left
		if (t.align == 1)       // centre
			x = -m.w / 2.0;
		else if (t.align == 2)  // right
			x = maxW / 2.0 - m.w;
		const double baseline = top + m.ascent;
		QRectF line(x, top, m.w, m.height);
		bool hasContent = false;
		for (const Tok &tk : laid[li]) {
			const QFontMetricsF fm(tk.font);
			if (tk.st.mark.isValid())
				ct.marks.push_back({QRectF(x, top, tk.w, m.height), tk.st.mark});
			QPainterPath &fill = fillFor(tk.st);
			if (!tk.space) {
				hasContent = hasContent || !tk.text.trimmed().isEmpty();
				double ex = x;
				for (const emoji::Piece &pc : emoji::split(tk.text)) {
					if (pc.isEmoji()) {
						line = line.united(emoji::square(tk.font, ex, baseline));
						ct.emoji.push_back({emoji::square(tk.font, ex, baseline), pc.key});
						ex += emoji::advance(tk.font);
					} else {
						line = line.united(fm.boundingRect(pc.text).translated(ex, baseline));
						fill.addText(QPointF(ex, baseline), tk.font, pc.text);
						ex += fm.horizontalAdvance(pc.text);
					}
				}
			}
			const double lw = std::max(1.0, fm.lineWidth());
			if (tk.st.underline)
				fill.addRect(QRectF(x, baseline + fm.underlinePos(), tk.w, lw));
			if (tk.st.strike)
				fill.addRect(QRectF(x, baseline - fm.strikeOutPos() - lw / 2.0, tk.w, lw));
			x += tk.w;
		}
		if (hasContent)
			ct.lines.push_back(line);
		top += m.height;
	}
	ct.path = QPainterPath();
	ct.path.setFillRule(Qt::WindingFill);
	for (CachedText::Fill &f : ct.fills) {
		f.path.setFillRule(Qt::WindingFill);
		ct.path.addPath(f.path);
	}
	ct.block = QRectF(-maxW / 2.0, -blockH / 2.0, maxW, blockH);
}

// The cache is per-thread: the preview composes on the GUI thread and the
// exporter on its worker, and QPainterPath is not shared safely between them.
CachedText &cachedText(const TlText &t, const QFont &f, QSize canvas)
{
	static thread_local QHash<TextPathKey, CachedText> cache;
	TextPathKey k;
	// The CASED text, not the typed text: two clips with the same words and
	// different case styles are two different paths, and keying on the raw
	// string would serve the first one's shape to the second.
	k.text = tlDisplayText(t);
	k.family = t.fontFamily;
	k.px = f.pixelSize();
	k.align = t.align;
	k.canvasH = canvas.height();
	k.canvasW = canvas.width();
	k.bold = t.bold;
	k.italic = t.italic;

	auto it = cache.find(k);
	if (it == cache.end()) {
		// Bounded, but generously: a subtitle lane is hundreds of captions,
		// and at 64 a scrub back through them rebuilt every one. A path is a
		// few KB; a thousand of them is nothing next to one decoded frame.
		if (cache.size() > 2048)
			cache.clear();
		CachedText ct;
		if (rich_text::hasTags(k.text))
			buildRichText(t, f, canvas, canvas.width() * kWrapShare, ct);
		else
			ct.path = buildTextPath(t, f, canvas.width() * kWrapShare, &ct.block, &ct.emoji, &ct.lines);
		it = cache.insert(k, ct);
	}
	return it.value();
}

// ---- Finished captions, as bitmaps -----------------------------------------
//
// The path cache above saves the SHAPING; what was left on every frame was the
// rasterising -- antialiased fills of every glyph, its outline and the box,
// ~94% of a frame with a caption on it. A caption that is not turning and not
// fading looks the same on every frame it is on screen, so it is drawn once
// into a transparent bitmap and copied after that.
//
// Exact rather than approximate: the bitmap is drawn with the caption's own
// sub-pixel offset (to 1/16 px) and copied at a whole-pixel position, so no
// resampling happens on the way out. Turning or fading captions take the
// direct path as before -- a fade drawn from a bitmap would composite its
// layers differently, and a turn would resample it.
struct TextSpriteKey {
	TlText t;
	int canvasW = 0, canvasH = 0;
	double scale = 1.0;
	int phaseX = 0, phaseY = 0; // sub-pixel offset, in 1/16 px

	bool operator==(const TextSpriteKey &o) const
	{
		return canvasW == o.canvasW && canvasH == o.canvasH && scale == o.scale && phaseX == o.phaseX &&
		       phaseY == o.phaseY && t == o.t;
	}
};

size_t qHash(const TextSpriteKey &k, size_t seed = 0)
{
	const TlText &t = k.t;
	return qHashMulti(seed, t.text, t.fontFamily, t.fontPx, t.bold, t.italic, t.color.rgba(), t.outlineWidth,
			  t.outlineColor.rgba(), t.boxEnabled, t.boxColor.rgba(), t.boxOpacity, t.boxPadX, t.boxPadY,
			  t.boxRadius, t.boxShape, t.align, t.verticalAlign, t.textCase, k.canvasW, k.canvasH,
			  k.scale, k.phaseX, k.phaseY);
}

struct TextSprite {
	QImage img;      // premultiplied, transparent around the caption
	QPoint origin;   // top-left relative to the caption's whole-pixel anchor
};

constexpr int kTextPhaseSteps = 256;

} // namespace

QSize TimelineCompositor::textNaturalSize(const TlText &t, QSize canvas)
{
	const QFont f = buildFont(t, canvas);
	CachedText &text = cachedText(t, f, canvas);
	const QRectF block = text.block;
	// The natural size INCLUDES the background, so the preview's selection
	// outline and hit-testing wrap the sticker rather than just the glyphs.
	const double k = textScale(canvas);
	if (t.boxEnabled && t.boxShape == TlTextBoxFitText) {
		const QRectF bounds = block.united(fittedBackground(text, t.boxPadX * k, t.boxPadY * k,
								     t.boxRadius * k).boundingRect());
		return QSize(std::max(1, int(std::ceil(2.0 * std::max(std::abs(bounds.left()), std::abs(bounds.right()))))),
			     std::max(1, int(std::ceil(2.0 * std::max(std::abs(bounds.top()), std::abs(bounds.bottom()))))));
	}
	const double px = t.boxEnabled ? t.boxPadX * k * 2.0 : 0.0;
	const double py = t.boxEnabled ? t.boxPadY * k * 2.0 : 0.0;
	return QSize(std::max(1, int(std::ceil(block.width() + px))),
		     std::max(1, int(std::ceil(block.height() + py))));
}

namespace {

QRectF captionPaintBounds(const CachedText &text, double outline, QRectF background)
{
	QRectF bounds = text.path.boundingRect().adjusted(-outline, -outline, outline, outline);
	bounds = bounds.united(background);
	for (const auto &mark : text.marks)
		bounds = bounds.united(mark.first);
	for (const auto &emoji : text.emoji)
		bounds = bounds.united(emoji.first);
	return bounds;
}

double alignedTextY(int align, const TlTransform &tf, int height, const QRectF &localBounds)
{
	if (align == TlTextAlignManual)
		return tf.posY * height;
	QTransform transform;
	if (std::abs(tf.rotation) > 0.001)
		transform.rotate(tf.rotation);
	const double scale = std::max(0.001, tf.scale);
	transform.scale(scale, scale);
	const QRectF bounds = transform.mapRect(localBounds);
	switch (align) {
	case TlTextAlignTop: return -bounds.top();
	case TlTextAlignMiddle: return height / 2.0 - bounds.center().y();
	case TlTextAlignBottom: return height - bounds.bottom();
	default: return tf.posY * height;
	}
}

} // namespace

QRectF TimelineCompositor::textRectOnCanvas(const TlText &t, const TlTransform &tf, QSize canvas)
{
	if (t.text.isEmpty() || canvas.isEmpty())
		return {};
	CachedText &text = cachedText(t, buildFont(t, canvas), canvas);
	const double k = textScale(canvas);
	QRectF background;
	if (t.boxEnabled) {
		background = t.boxShape == TlTextBoxFitText
			? fittedBackground(text, t.boxPadX * k, t.boxPadY * k, t.boxRadius * k).boundingRect()
			: text.block.adjusted(-t.boxPadX * k, -t.boxPadY * k, t.boxPadX * k, t.boxPadY * k);
	}
	const QRectF bounds = text.block.united(captionPaintBounds(text, t.outlineWidth * k, background));
	const double scale = std::max(0.001, tf.scale);
	const double halfW = std::max(std::abs(bounds.left()), std::abs(bounds.right())) * scale;
	const double halfH = std::max(std::abs(bounds.top()), std::abs(bounds.bottom())) * scale;
	const double y = alignedTextY(t.verticalAlign, tf, canvas.height(), bounds);
	return QRectF(tf.posX * canvas.width() - halfW, y - halfH, 2.0 * halfW, 2.0 * halfH);
}

QRectF TimelineCompositor::clipRectOnCanvas(const TlTransform &tf, QSize canvas, QSize srcSize)
{
	if (srcSize.width() <= 0 || srcSize.height() <= 0 || canvas.width() <= 0 || canvas.height() <= 0)
		return QRectF();
	// Fit the source inside the canvas (preserving aspect), then apply the pose's
	// zoom and centre it at the normalised position.
	const double fit = std::min(double(canvas.width()) / srcSize.width(),
				    double(canvas.height()) / srcSize.height());
	const double s = fit * std::max(0.001, tf.scale);
	const double w = srcSize.width() * s;
	const double h = srcSize.height() * s;
	const double cx = tf.posX * canvas.width();
	const double cy = tf.posY * canvas.height();
	return QRectF(cx - w / 2.0, cy - h / 2.0, w, h);
}

bool TimelineCompositor::isWholeCanvas(const TlTransform &tf)
{
	// Deliberately exact-ish rather than "close enough": at scale 1.001 the area
	// really is slightly larger than the canvas and clipping to it is a no-op, so
	// treating it as whole costs nothing -- but a clip at 0.999 is being
	// deliberately inset, and rounding that up to "everything" would silently
	// ignore what the user did.
	return tf.scale >= 1.0 && std::abs(tf.posX - 0.5) < 1e-9 && std::abs(tf.posY - 0.5) < 1e-9 &&
	       std::abs(tf.rotation) < 1e-9 && tf.opacity >= 1.0;
}

QPainterPath TimelineCompositor::effectAreaPath(const TlTransform &tf, QSize canvas)
{
	QPainterPath path;
	if (canvas.width() <= 0 || canvas.height() <= 0)
		return path;
	const double s = std::max(0.001, tf.scale);
	const double w = canvas.width() * s;
	const double h = canvas.height() * s;
	const double cx = tf.posX * canvas.width();
	const double cy = tf.posY * canvas.height();

	QTransform t;
	t.translate(cx, cy);
	if (std::abs(tf.rotation) > 0.001)
		t.rotate(tf.rotation);
	path.addRect(QRectF(-w / 2.0, -h / 2.0, w, h));
	return t.map(path);
}

void TimelineCompositor::drawTextClip(QPainter &p, const TlClip &c, const TlTransform &tf, QSize canvas)
{
	const TlText &t = c.text;
	if (t.text.isEmpty())
		return;
	const QFont f = buildFont(t, canvas);
	CachedText &ct = cachedText(t, f, canvas);
	const QPainterPath &path = ct.path;
	const QRectF &block = ct.block;
	const double k = textScale(canvas);
	// Like the font and box, outline width is authored for a 1080-tall canvas.
	const double outline = t.outlineWidth * k;

	// The outline, built once per caption and width (see CachedText).
	const auto ensureStroke = [&]() {
		if (outline > 0.01 && ct.strokeWidth != outline) {
			QPainterPathStroker stroker;
			stroker.setWidth(outline * 2.0); // straddles the glyph edge
			stroker.setJoinStyle(Qt::RoundJoin);
			stroker.setCapStyle(Qt::RoundCap);
			ct.stroke = stroker.createStroke(path);
			ct.strokeWidth = outline;
		}
	};
	// The box, in the caption's own (unscaled) space.
	const QRectF box = block.adjusted(-t.boxPadX * k, -t.boxPadY * k, t.boxPadX * k, t.boxPadY * k);
	const double boxR = std::min(t.boxRadius * k, std::min(box.width(), box.height()) / 2.0);
	const QPainterPath *fittedBox = t.boxEnabled && t.boxShape == TlTextBoxFitText
		? &fittedBackground(ct, t.boxPadX * k, t.boxPadY * k, t.boxRadius * k) : nullptr;
	const auto paintBounds = [&] {
		return captionPaintBounds(ct, outline, t.boxEnabled ? (fittedBox ? fittedBox->boundingRect() : box) : QRectF());
	};
	const double centreY = t.verticalAlign == TlTextAlignManual ? tf.posY * canvas.height()
		: alignedTextY(t.verticalAlign, tf, canvas.height(), block.united(paintBounds()));
	const auto paintCaption = [&](QPainter &q) {
		if (t.boxEnabled) {
			QColor fill = t.boxColor;
			fill.setAlphaF(float(std::clamp(t.boxOpacity, 0.0, 1.0)));
			q.setPen(Qt::NoPen);
			q.setBrush(fill);
			if (fittedBox)
				q.drawPath(*fittedBox);
			else
				q.drawRoundedRect(box, boxR, boxR);
		}
		for (const auto &mk : ct.marks)
			q.fillRect(mk.first, mk.second);
		if (outline > 0.01) {
			ensureStroke();
			q.fillPath(ct.stroke, t.outlineColor);
		}
		if (!ct.rich) {
			q.fillPath(path, t.color);
		} else {
			for (const CachedText::Fill &f : ct.fills) {
				QColor c = f.color.isValid() ? f.color : t.color;
				if (f.alpha >= 0)
					c.setAlpha(f.alpha);
				q.fillPath(f.path, c);
			}
		}
		// The emoji, in their own colours, over the outline: the artwork
		// has its own dark edge, so it reads on any background.
		if (!ct.emoji.isEmpty()) {
			q.save();
			q.setRenderHint(QPainter::SmoothPixmapTransform, true);
			const QTransform &m = q.worldTransform();
			const double dev = std::hypot(m.m11(), m.m12());
			for (const auto &e : ct.emoji) {
				const QImage img = emoji::image(e.second, int(std::ceil(e.first.width() * dev)));
				if (!img.isNull())
					q.drawImage(e.first, img);
			}
			q.restore();
		}
	};

	// Not turning, not fading, and drawn by a painter with no transform of its
	// own: copy the finished bitmap (see TextSprite above).
	if (std::abs(tf.rotation) < 0.001 && tf.opacity >= 0.999 && p.transform().isIdentity()) {
		static thread_local QHash<TextSpriteKey, TextSprite> sprites;
		static thread_local qint64 spriteBytes = 0;
		const double s = std::max(0.001, tf.scale);
		const double cx = tf.posX * canvas.width(), cy = centreY;
		const double ax = std::floor(cx), ay = std::floor(cy);
		int phx = int(std::lround((cx - ax) * kTextPhaseSteps));
		int phy = int(std::lround((cy - ay) * kTextPhaseSteps));
		double axi = ax, ayi = ay;
		if (phx == kTextPhaseSteps) { phx = 0; axi += 1.0; }
		if (phy == kTextPhaseSteps) { phy = 0; ayi += 1.0; }
		TextSpriteKey key;
		key.t = t;
		key.canvasW = canvas.width();
		key.canvasH = canvas.height();
		key.scale = s;
		key.phaseX = phx;
		key.phaseY = phy;
		auto it = sprites.find(key);
		if (it == sprites.end()) {
			// Everything the caption can paint, in its own space: the glyphs,
			// their scaled outline and the box.
			const QRectF local = paintBounds();
			const double px = double(phx) / kTextPhaseSteps, py = double(phy) / kTextPhaseSteps;
			const int left = int(std::floor(px + local.left() * s)) - 2;
			const int top = int(std::floor(py + local.top() * s)) - 2;
			const int right = int(std::ceil(px + local.right() * s)) + 2;
			const int bottom = int(std::ceil(py + local.bottom() * s)) + 2;
			TextSprite sp;
			sp.origin = QPoint(left, top);
			sp.img = QImage(std::max(1, right - left), std::max(1, bottom - top),
					QImage::Format_ARGB32_Premultiplied);
			sp.img.fill(Qt::transparent);
			{
				QPainter q(&sp.img);
				q.setRenderHint(QPainter::Antialiasing, true);
				q.translate(px - left, py - top);
				q.scale(s, s);
				paintCaption(q);
			}
			// Bounded by memory: captions at many sizes (a zoom animation)
			// would otherwise pile up one bitmap per frame.
			const qint64 bytes = sp.img.sizeInBytes();
			if (spriteBytes + bytes > (qint64(512) << 20) || sprites.size() > 4096) {
				sprites.clear();
				spriteBytes = 0;
			}
			spriteBytes += bytes;
			it = sprites.insert(key, sp);
		}
		p.drawImage(QPoint(int(axi) + it->origin.x(), int(ayi) + it->origin.y()), it->img);
		return;
	}

	p.save();
	p.setOpacity(std::clamp(tf.opacity, 0.0, 1.0));
	// Position, spin and zoom: the text transforms about its own centre, like a
	// video clip (the path below is already built centred on the origin).
	p.translate(tf.posX * canvas.width(), centreY);
	if (std::abs(tf.rotation) > 0.001)
		p.rotate(tf.rotation);
	p.scale(std::max(0.001, tf.scale), std::max(0.001, tf.scale));
	p.setRenderHint(QPainter::Antialiasing, true);
	// `block` is the union box of every line, so a multi-line caption gets one
	// continuous sticker rather than a bar per line; padding and radius scale
	// with the font (see paintCaption above, shared with the bitmap path).
	paintCaption(p);
	p.restore();
}

void TimelineCompositor::drawClip(QPainter &p, const TlClip &c, const TlTransform &tf, QSize canvas,
				  const QImage &sourceFrame)
{
	if (c.type == TlClip::Type::Text) {
		drawTextClip(p, c, tf, canvas);
		return;
	}
	if (sourceFrame.isNull())
		return;
	// Per-clip crop first, then fit+zoom+position the remaining region.
	//
	// The crop is a source RECTANGLE handed to drawImage, not a cropped copy of
	// the frame: copying allocated and blitted the whole cropped region on every
	// frame of every cropped clip, and QPainter can read the sub-rectangle
	// directly for nothing.
	QRect srcRect(QPoint(0, 0), sourceFrame.size());
	if (!c.crop.isNull() && c.crop.width() > 1 && c.crop.height() > 1) {
		const QRect r = c.crop.intersected(srcRect);
		if (r.width() > 1 && r.height() > 1)
			srcRect = r;
	}
	const QRectF dst = clipRectOnCanvas(tf, canvas, srcRect.size());
	if (dst.isEmpty())
		return;
	// An opaque-tagged frame (RGBX8888: a decoded video frame, a photo without
	// transparency -- see FrameSeeker::toImage) is handed to QPainter as such
	// ONLY when it lands on the canvas 1:1 at whole pixels. That is the draw
	// where the tag pays -- the plain blit runs in a third of the time -- and
	// the one where it is proven byte-identical to drawing the frame as
	// straight alpha. Scaled or rotated, QPainter's smooth resampling of an
	// opaque source rounds a shade differently (one count per byte), so those
	// draws go through a view of the SAME bytes tagged RGBA8888, exactly as
	// before the tag existed. The view copies nothing.
	QImage drawn = sourceFrame;
	if (sourceFrame.format() == QImage::Format_RGBX8888) {
		const bool oneToOne = std::abs(tf.rotation) <= 0.001 &&
				      std::abs(dst.width() - srcRect.width()) < 1e-6 &&
				      std::abs(dst.height() - srcRect.height()) < 1e-6 &&
				      std::abs(dst.x() - std::round(dst.x())) < 1e-6 &&
				      std::abs(dst.y() - std::round(dst.y())) < 1e-6;
		if (!oneToOne)
			drawn = QImage(sourceFrame.constBits(), sourceFrame.width(), sourceFrame.height(),
				       sourceFrame.bytesPerLine(), QImage::Format_RGBA8888);
	}
	p.save();
	p.setOpacity(std::clamp(tf.opacity, 0.0, 1.0));
	p.setRenderHint(QPainter::SmoothPixmapTransform, true);
	if (std::abs(tf.rotation) > 0.001) { // spin about the clip's own centre
		const QPointF c = dst.center();
		p.translate(c);
		p.rotate(tf.rotation);
		p.translate(-c);
	}
	p.drawImage(dst, drawn, srcRect);
	p.restore();
}
namespace {

QSize logicalScriptSize(const TlClip &clip, QSize original, QSize canvas)
{
	if (clip.type == TlClip::Type::Text)
		return TimelineCompositor::textNaturalSize(clip.text, canvas);
	if (original.isEmpty())
		return QSize(0, 0);
	QRect sourceRect(QPoint(0, 0), original);
	if (!clip.crop.isNull() && clip.crop.width() > 1 && clip.crop.height() > 1) {
		const QRect cropped = clip.crop.intersected(sourceRect);
		if (cropped.width() > 1 && cropped.height() > 1)
			sourceRect = cropped;
	}
	const double fit = std::min(1.0, std::min(double(canvas.width()) / original.width(),
					       double(canvas.height()) / original.height()));
	return QSize(std::max(1, int(std::lround(sourceRect.width() * fit))),
		     std::max(1, int(std::lround(sourceRect.height() * fit))));
}

} // namespace

QImage TimelineCompositor::compose(const TimelineModel &m, qint64 outMs, QSize canvas, FrameProvider &fp,
				   TransformEvaluator *eval, double fps, QSize logicalCanvas, RenderError *error,
				   const ComponentRegistry *registry)
{
	return composeAtTime(m, double(outMs), canvas, fp, eval, fps, logicalCanvas, error, registry);
}

QImage TimelineCompositor::composeAtTime(const TimelineModel &m, double exactOutMs, QSize canvas, FrameProvider &fp,
					 TransformEvaluator *eval, double fps, QSize logicalCanvas, RenderError *error,
					 const ComponentRegistry *registry)
{
	const ComponentRegistry &registryRef = registry ? *registry : ComponentRegistry::instance();
	const qint64 outMs = qint64(std::llround(exactOutMs));
	// Integer clip boundaries must not be crossed early by rounding an output
	// tick, e.g. 66.667 ms into a clip that starts at 67 ms.
	const qint64 lookupMs = qint64(std::floor(exactOutMs + 1e-7));
	if (error)
		*error = {};
	const auto fail = [error](const char *code, const QString &message, int track = -1, int clip = -1) {
		if (error)
			*error = {QString::fromLatin1(code), message, track, clip};
		return QImage();
	};
	if (canvas.width() <= 0 || canvas.height() <= 0)
		return fail("TL-CANVAS-SIZE", QStringLiteral("The render canvas has invalid dimensions."));
	if (!logicalCanvas.isValid() || logicalCanvas.isEmpty())
		logicalCanvas = canvas;
	QImage out(canvas, QImage::Format_RGBA8888);
	if (out.isNull())
		return fail("TL-CANVAS-ALLOC", QStringLiteral(
			"Qt could not allocate the RGBA image for the timeline canvas. "
			"Available memory may be insufficient, or the dimensions may exceed image limits."));
	out.fill(m.backgroundColor);

	QPainter p(&out);
	if (!p.isActive())
		return fail("TL-PAINTER-INIT", QStringLiteral("Qt could not start drawing on the timeline canvas."));
	p.setRenderHint(QPainter::Antialiasing, true);
	// Index order is display order (0 = top lane) and the HIGHER lane renders in
	// FRONT, so walk the tracks back-to-front: the last index is drawn first and
	// index 0 lands on top. `hidden` skips a video track without touching its
	// audio; `muted` only affects the mix.
	for (int ti = m.tracks.size() - 1; ti >= 0; --ti) {
		const TlTrack &t = m.tracks[ti];

		// An effect track grades everything composited SO FAR -- which, walking
		// back-to-front, is exactly the tracks below it. Tracks above are drawn
		// after this and are untouched, and two overlapping effect tracks stack
		// in track order (top applied last). That order comes from the track
		// list, so repeated exports are identical by construction.
		if (t.kind == TlTrack::Kind::Effect) {
			if (t.hidden)
				continue;
			const int ei = t.clipAt(lookupMs);
			if (ei < 0)
				continue;
			const TlClip &ec = t.clips[ei];
			if (ec.type != TlClip::Type::Effect)
				continue;
			const bool hasComponents = !ec.components.isEmpty();
			if (!hasComponents && !ec.fx.enabled)
				continue;
			// The stack is built HERE, before the area, because the area is
			// partly its answer to give. It used to be built further down and
			// asked only for pixels, which meant an effect clip ran the Pixel
			// and Composite stages and nothing else -- so a Transform-stage
			// component on one did nothing at all, silently. Always Rotate,
			// Always Grow, Always Zoom and Transform were all inert there, on a
			// clip whose own comment promises you can spin it.
			std::unique_ptr<ComponentStack> stack;
			EvalContext ectx;
			if (hasComponents) {
				// No conflict scan: this runs per frame and the
				// composite never reads warnings(). The Inspector
				// does its own, once, when the selection changes.
				stack.reset(new ComponentStack(ec.components, registryRef, false));
				ectx.tMs = outMs - ec.outStartMs;
				ectx.outMs = outMs;
				ectx.durMs = std::max<qint64>(1, ec.outDurationMs());
				ectx.fps = fps;
				// The project's size, not the render size: a half-resolution
				// preview must not change what a component computes.
				ectx.canvas = logicalCanvas;
				ectx.scriptSize = logicalCanvas;
			}

			// An effect clip has a transform like any other clip, and it
			// bounds WHERE the grade lands: move it, shrink it, spin it, and
			// only that part of the picture is affected. At the default pose
			// (centred, scale 1, no rotation) the area is the whole canvas, so
			// an effect clip nobody has moved behaves exactly as it did.
			//
			// Seeded with the clip's own pose and then run through the Transform
			// stage, exactly as an ordinary clip's pose is -- which is what makes
			// "spin it" something a component can do and not just a slider.
			const TlTransform exf = stack ? stack->evaluatePose(ectx, ec.transformAt(outMs)).xf
						      : ec.transformAt(outMs);
			const QPainterPath area = effectAreaPath(exf, out.size());
			const bool whole = isWholeCanvas(exf);

			// The painter has to be closed before the pixels are touched
			// directly, and reopened for whatever is drawn on top.
			p.end();

			// Grading a cut-out is only safe when nothing in the stack reads
			// its NEIGHBOURS: a blur handed a sub-rect samples the cut edge
			// instead of the pixels really there and leaves a seam at the
			// border. So a point-op stack -- a curve, a matrix, a hue rotation
			// -- grades just the area's bounding box, and everything else
			// grades the whole frame and is painted back through the clip path,
			// exactly as before.
			//
			// Worth the branch: at 1080p a quarter-area effect costs 0.48 ms
			// against 2.24 ms, and the copy 0.20 ms against 0.75 ms.
			// An effect clip's Pixel components run over the composite so far,
			// which IS everything below this track -- the same reach
			// Effects::apply had. On an ordinary clip the identical components
			// see only that clip's own frame; what they grade is decided by
			// where the clip sits, not by the component.
			// (The stack itself was built above, where the area needed it.)

			QRect sub;
			if (!whole && stack && stack->pixelStageIsPointOp())
				sub = area.boundingRect().toAlignedRect().intersected(out.rect());

			QImage graded;   // the whole frame, when a sub-rect will not do
			QImage patch;    // just the area's box, when it will
			QString pixelError;
			if (!sub.isEmpty()) {
				patch = out.copy(sub);
				if (patch.isNull())
					return fail("TL-EFFECT-ALLOC", QStringLiteral(
						"Qt could not allocate the image copy needed for this effect area."), ti, ei);
				stack->evaluatePixels(ectx, patch, &pixelError);
			} else {
				if (!whole) {
					graded = out.copy();
					if (graded.isNull())
						return fail("TL-EFFECT-ALLOC", QStringLiteral(
							"Qt could not allocate the image copy needed for this effect."), ti, ei);
				}
				QImage &target = whole ? out : graded;
				if (stack)
					stack->evaluatePixels(ectx, target, &pixelError);
				else // not yet migrated: a project still carrying the old fx
					Effects::apply(target, ec.fx, outMs - ec.outStartMs);
			}
			if (!pixelError.isEmpty() || (!sub.isEmpty() ? patch.isNull() : (whole ? out : graded).isNull()))
				return fail("TL-EFFECT-FRAME", pixelError.isEmpty()
					? QStringLiteral("The effect returned an empty image.") : pixelError, ti, ei);
			if (!p.begin(&out))
				return fail("TL-PAINTER-INIT", QStringLiteral(
					"Qt could not resume drawing after processing the effect."), ti, ei);
			p.setRenderHint(QPainter::Antialiasing, true);
			// One paint-back for both routes: the sub-rect goes at its own
			// offset, the whole-frame copy at the origin. `whole` graded in
			// place and has nothing to paint.
			if (!whole) {
				p.save();
				p.setClipPath(area);
				// Opacity fades the grade in and out without touching what is
				// under it -- the natural reading of an effect clip's own
				// opacity, and keyframeable like every other pose channel.
				p.setOpacity(std::clamp(exf.opacity, 0.0, 1.0));
				if (!sub.isEmpty())
					p.drawImage(sub.topLeft(), patch);
				else
					p.drawImage(0, 0, graded);
				p.restore();
			}
			continue;
		}

		if (t.kind != TlTrack::Kind::Video || t.hidden)
			continue;

		// Draw one of this track's clips onto an arbitrary painter. Pulled out
		// so an overlap can render its two clips into their own layers and blend
		// them, using exactly the same decode/script/transform path a lone clip
		// takes -- a transition must not be a second, subtly different renderer.
		auto renderClip = [&](QPainter &into, int ci, int decoderSlot = 0) -> bool {
			const TlClip &c = t.clips[ci];

			// The clip's components, in resolved order. Built once per clip per
			// frame; an empty list costs one branch, which is what almost every
			// clip will be until the port finishes.
			const bool hasComponents = !c.components.isEmpty();
			std::unique_ptr<ComponentStack> stack;
			EvalContext ectx;
			if (hasComponents) {
				// As above: no conflict scan on the render path.
				stack.reset(new ComponentStack(c.components, registryRef, false));
				ectx.tMs = outMs - c.outStartMs;
				ectx.outMs = outMs;
				ectx.durMs = std::max<qint64>(1, c.outDurationMs());
				ectx.fps = fps;
				// The project's size, not the render size: a half-resolution
				// preview must not change what a component computes.
				ectx.canvas = logicalCanvas;
				if (c.type == TlClip::Type::Text)
					ectx.srcSize = textNaturalSize(c.text, logicalCanvas);
				else if (c.crop.isValid() && !c.crop.isEmpty())
					ectx.srcSize = c.crop.size();
				else if (c.type == TlClip::Type::Video || c.type == TlClip::Type::Image)
					ectx.srcSize = fp.sourceSize(c.sourceId);
				ectx.scriptSize = logicalScriptSize(c, fp.sourceSize(c.sourceId), logicalCanvas);
				// Captions are drawn directly with QPainter, without a source
				// image for Pixel components. Older projects can still carry a
				// shader here: report that unsupported target instead of exporting
				// a caption with its requested effect silently omitted.
				if (c.type == TlClip::Type::Text) {
					for (const ComponentInstance &inst : c.components) {
						if (!inst.enabled || !inst.typeId.startsWith(QLatin1String("harpia.shader.")) ||
						    envelopeIsEmpty(componentWeight(ectx.tMs, ectx.durMs, inst.inMs, inst.outMs)))
							continue;
						const ComponentType *type = registryRef.find(inst.typeId);
						fail("TL-EFFECT-TARGET", QStringLiteral("Shader effect \"%1\" [%2] cannot render directly on a text clip. "
							"Move it to an effect clip above the text, or disable/remove the shader.")
							.arg(type ? type->displayName : inst.typeId.mid(14), inst.typeId), ti, ci);
						return false;
					}
				}
			}

			// Time stage FIRST, because which source instant to decode is its
			// answer to give. Everything after this point is working on the
			// frame the Time components chose.
			double srcMs = c.srcAtOutputTime(exactOutMs);
			ClipState cstate;
			if (hasComponents) {
				// The caption goes in so a Source-stage component can rewrite
				// it. What comes back is what gets drawn; the clip's own text
				// is never touched.
				const QString caption = c.text.text;
				cstate = stack->evaluatePose(
					ectx, c.transformAt(outMs),
					c.type == TlClip::Type::Text ? &caption : nullptr,
					c.type == TlClip::Type::Text ? &c.words : nullptr);
				if (std::abs(cstate.timeScale - 1.0) > 1e-9) {
					const double off = std::clamp(
						exactOutMs - double(c.outStartMs), 0.0, double(c.outDurationMs()));
					srcMs = double(c.srcStartMs) + off *
						(c.speed > 0.01 ? c.speed : 1.0) * cstate.timeScale;
				}
			}

			// Decode before scripting, not after: a script needs the clip's pixel
			// size to work out where a point in the picture lands on the canvas,
			// and that is only known once the frame (or the caption) exists.
			QImage frame;
			// The crop is in the SOURCE's pixels, but the frame may be a
			// smaller copy (a still's preview copy, video decoded at preview
			// size). Moved onto the frame so the same part is cut either way.
			const TlClip *drawn = &c;
			TlClip cropped;
			if (c.type == TlClip::Type::Video || c.type == TlClip::Type::Image) {
				// Which track is asking, so a sequential provider can keep
				// one decoder per stack rather than one per source.
				fp.setTrack(ti);
				fp.setDecoderSlot(decoderSlot);
				frame = fp.frameFor(c.sourceId, qint64(std::llround(srcMs)));
				if (!frame.isNull() && !c.crop.isNull() && c.crop.width() > 1 && c.crop.height() > 1) {
					const QSize original = fp.sourceSize(c.sourceId);
					if (!original.isEmpty() && original != frame.size()) {
						cropped = c;
						cropped.crop = cropForFrame(c.crop, original, frame.size());
						drawn = &cropped;
					}
				}
			}

			// Base pose / keyframes, then the Transform components, then the
			// clip's scripts on top of both. Scripts stay last of the three
			// because that is where they already were, and moving them would
			// change what existing projects render.
			TlTransform tf = hasComponents ? cstate.xf : c.transformAt(outMs);
			if (eval && !c.scripts.isEmpty()) {
				ScriptContext sctx;
				// The project's size, not the render size: a preview at half
				// resolution must not change what a script computes.
				sctx.canvasW = logicalCanvas.width();
				sctx.canvasH = logicalCanvas.height();
				// Use project geometry directly, including text measurement.
				// Scaling decoded pixels or rounded half-size glyph bounds back
				// up changes the context on small sources and wrapped captions.
				QSize original = fp.sourceSize(c.sourceId);
				if (original.isEmpty())
					original = frame.size();
				const QSize natural = logicalScriptSize(c, original, logicalCanvas);
				sctx.clipW = natural.width();
				sctx.clipH = natural.height();
				sctx.fps = fps;
				sctx.index = ci;
				sctx.globalTime = double(outMs) / 1000.0;
				// Stacked: each script starts from what the previous one
				// produced, so scripts driving different channels compose and a
				// later one wins on a channel they share.
				for (const TlScript &s : c.scripts) {
					if (s.name.isEmpty())
						continue;
					tf = eval->apply(ClipScript{s.name, s.params}, tf, c, outMs, sctx);
				}
			}
			// Per-option framing follows the shared animation/components/scripts.
			tf = c.withOptionPosition(tf);
			// Pixel stage, on the clip's own frame before it is placed on the
			// canvas — so a component blurs the clip, not everything under it.
			// Text clips have no frame to hand over; they are drawn straight to
			// the canvas, and are the next thing the Source stage will fix.
			if (hasComponents && !frame.isNull()) {
				// A component may write alpha (a mask cuts the clip out),
				// and on an opaque-tagged frame (RGBX8888, see
				// FrameSeeker::toImage) that would be ignored when drawn.
				// Retag it as straight alpha first: the same bytes, and the
				// fourth byte is 255 throughout, so nothing else changes.
				if (frame.format() == QImage::Format_RGBX8888)
					frame.reinterpretAsFormat(QImage::Format_RGBA8888);
				QString pixelError;
				stack->evaluatePixels(ectx, frame, &pixelError);
				if (!pixelError.isEmpty() || frame.isNull()) {
					fail("TL-EFFECT-FRAME", pixelError.isEmpty()
						? QStringLiteral("A clip effect returned an empty image.") : pixelError, ti, ci);
					return false;
				}
			}

			// A caption a component rewrote is drawn as the component left
			// it. Copying the clip to change one string is cheap next to
			// rendering it, and it keeps drawClip a pure function of what it
			// is handed rather than something that has to know about stages.
			if (c.type == TlClip::Type::Text && cstate.textValid &&
			    (cstate.text != c.text.text || !cstate.caret.isEmpty())) {
				TlClip shown = c;
				shown.text.text = cstate.text + cstate.caret;
				drawClip(into, shown, tf, canvas, frame);
				return true;
			}
			drawClip(into, *drawn, tf, canvas, frame);
			return true;
		};

		// Two clips covering the same instant on one track IS a transition --
		// there is no separate object to create or delete. Pull them apart and
		// it stops happening on its own.
		int oi = -1, ii = -1;
		if (t.overlapAt(lookupMs, &oi, &ii) && t.clips[ii].transition.enabled) {
			const TlClip &inc = t.clips[ii];
			const qint64 span = t.overlapBefore(ii);
			if (span > 0) {
				QImage layerA(canvas, QImage::Format_RGBA8888);
				QImage layerB(canvas, QImage::Format_RGBA8888);
				if (layerA.isNull() || layerB.isNull())
					return fail("TL-TRANSITION-ALLOC", QStringLiteral(
						"Qt could not allocate the two image layers needed for the transition."), ti, ii);
				layerA.fill(Qt::transparent);
				layerB.fill(Qt::transparent);
				{
					QPainter pa(&layerA);
					if (!pa.isActive())
						return fail("TL-PAINTER-INIT", QStringLiteral(
							"Qt could not draw the outgoing transition layer."), ti, oi);
					pa.setRenderHint(QPainter::Antialiasing, true);
					if (!renderClip(pa, oi))
						return QImage();
				}
				{
					QPainter pb(&layerB);
					if (!pb.isActive())
						return fail("TL-PAINTER-INIT", QStringLiteral(
							"Qt could not draw the incoming transition layer."), ti, ii);
					pb.setRenderHint(QPainter::Antialiasing, true);
					if (!renderClip(pb, ii, 1))
						return QImage();
				}
				const double u = std::clamp(
					double(outMs - inc.outStartMs) / double(span), 0.0, 1.0);
				const QImage blended = Transitions::blend(layerA, layerB, u, inc.transition);
				if (blended.isNull())
					return fail("TL-TRANSITION-FRAME", QStringLiteral(
						"The transition returned an empty blended image."), ti, ii);
				p.drawImage(0, 0, blended);
				continue;
			}
		}

		const int ci = t.clipAt(lookupMs);
		if (ci < 0)
			continue;
		if (!renderClip(p, ci))
			return QImage();
	}
	p.end();

	// An Inverse Selection is an effect clip, applied by the effect-track branch
	// above at the point in the stack where its track sits -- so it dims exactly
	// the tracks below it, and what is above stays clear. There is no
	// project-wide pass here any more.
	return out;
}

} // namespace harpia
