#pragma once

// Renders one output frame of the multi-track timeline.
//
// The SAME compositor drives the live preview (GUI thread) and the exporter
// (worker thread) — QImage/QPainter need no GUI — so what you see in the editor
// is what gets encoded. Video tracks composite bottom-to-top (a later track
// index draws on top); text clips are drawn with QPainter using the same
// transform system, so they zoom/move/animate exactly like video clips.

#include "TimelineModel.hpp"

#include <QImage>
#include <QPainterPath>
#include <QRectF>
#include <QSize>

class QPainter;

namespace harpia {

class ComponentRegistry;

class TimelineCompositor {
public:
	struct RenderError {
		QString code;
		QString message;
		int track = -1;
		int clip = -1;
	};

	// Supplies decoded source frames. The preview implementation seeks the
	// window's FrameSeekers; the exporter uses its own worker-side decoders.
	class FrameProvider {
	public:
		virtual ~FrameProvider() = default;
		// RGB(A) frame for a source at a source-time, or a null QImage.
		virtual QImage frameFor(int sourceId, qint64 srcMs) = 0;
		// The source's pixel size when known without decoding, else empty.
		// Lets a pose component (Slide to Position) know how big the clip is
		// before its frame exists.
		virtual QSize sourceSize(int sourceId) { Q_UNUSED(sourceId); return QSize(); }

		// The track the clip being decoded lives on, set by compose() before
		// every frameFor() call. A random-access provider can ignore it; a
		// SEQUENTIAL one must not.
		//
		// One source can be on screen from several tracks at once -- stacked
		// for a picture-in-picture, split and layered, or simply the same
		// recording used twice -- each at a DIFFERENT source timestamp. A
		// single roll-forward decoder cannot serve two positions: whichever
		// clip asks second drags it past the first, and the first is then
		// answered forever with the second one's frame. Keying the decoder by
		// (source, track) gives each stack its own position. During an overlap,
		// decoderSlot() distinguishes the two clips sharing that track. Both
		// identifiers are stable across frames.
		int track() const { return track_; }
		void setTrack(int index) { track_ = index; }
		// An overlap needs two independent positions even when both clips use
		// the same source on one track. Ordinary/outgoing clips use slot zero;
		// the incoming transition layer uses slot one.
		int decoderSlot() const { return decoderSlot_; }
		void setDecoderSlot(int slot) { decoderSlot_ = slot; }

	private:
		int track_ = 0;
		int decoderSlot_ = 0;
	};

	// Compose every visible track at `outMs` onto a `canvas`-sized RGBA image.
	// `eval` (optional) applies each clip's transform script on top of its base
	// pose / keyframes. A QJSEngine isn't thread-safe, so pass the evaluator
	// belonging to the CALLING thread (the preview's, or the export worker's).
	// `canvas` is what actually gets rendered. `logicalCanvas` is the project's
	// real output size, reported to scripts as ctx.canvasW/H — pass it when
	// rendering a reduced-size preview so a script doing pixel maths behaves the
	// same on screen as it will in the export. Defaults to `canvas`.
	// On failure, `error` identifies the render stage and affected clip. It is
	// cleared on every call, including successful renders.
	// A worker may pass an immutable registry snapshot so effect hot reloads
	// cannot mutate the component definitions while it renders.
	static QImage compose(const TimelineModel &m, qint64 outMs, QSize canvas, FrameProvider &fp,
			      class TransformEvaluator *eval = nullptr, double fps = 30.0,
			      QSize logicalCanvas = QSize(), RenderError *error = nullptr,
			      const ComponentRegistry *registry = nullptr);
	// Export clock: retain fractional milliseconds until clip speed and Time
	// components have mapped the position into the source. The preview keeps
	// using compose(); keyframes and component envelopes use their usual
	// millisecond clock in both paths.
	static QImage composeAtTime(const TimelineModel &m, double outMs, QSize canvas, FrameProvider &fp,
				    class TransformEvaluator *eval = nullptr, double fps = 30.0,
				    QSize logicalCanvas = QSize(), RenderError *error = nullptr,
				    const ComponentRegistry *registry = nullptr);

	// Where a clip is drawn on the canvas at this pose, in canvas pixels. Used by
	// the preview to hit-test and drag the selected clip. `srcSize` is the clip's
	// natural pixel size (its cropped source size, or the measured text size).
	static QRectF clipRectOnCanvas(const TlTransform &tf, QSize canvas, QSize srcSize);

	// The region of the canvas an effect clip grades, from its pose. An effect
	// has no source to fit, so its natural size IS the canvas: scale 1 centred
	// covers everything, which is what an effect clip nobody has moved should
	// still do. Rotation makes it a path rather than a rect.
	static QPainterPath effectAreaPath(const TlTransform &tf, QSize canvas);
	// True when that path is the whole canvas, so the caller can take the cheap
	// route and grade in place instead of copying the frame.
	static bool isWholeCanvas(const TlTransform &tf);

	// Natural (unscaled) size a text clip occupies on a given canvas.
	static QSize textNaturalSize(const TlText &t, QSize canvas);
	// The unrotated text selection box, centred on the resolved transform pivot.
	static QRectF textRectOnCanvas(const TlText &t, const TlTransform &tf, QSize canvas);

	// Draw one clip onto an open painter over `canvas`. Exposed so the preview can
	// re-render a single clip (e.g. selection outlines) with the same math.
	static void drawClip(QPainter &p, const TlClip &c, const TlTransform &tf, QSize canvas,
			     const QImage &sourceFrame);

private:
	static void drawTextClip(QPainter &p, const TlClip &c, const TlTransform &tf, QSize canvas);
};

} // namespace harpia
