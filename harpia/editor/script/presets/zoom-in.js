// Zoom and focus on a point in the picture. The component envelope controls timing.

//@param zoom   float 1.0 6.0 2.0  Zoom level
//@param focusX float 0.0 1.0 0.5  Focus X
//@param focusY float 0.0 1.0 0.5  Focus Y

// Multiplies into the clip's own zoom rather than replacing it, so the
// Inspector's Zoom still means something with this script attached.
function baseScale(ctx) { return ctx.base ? ctx.base.scale : 1; }

function scale(t, u, dur, ctx) {
    return baseScale(ctx) * zoom;
}

function position(t, u, dur, ctx) {
    const s = scale(t, u, dur, ctx);

    // Focus X/Y is a point in the PICTURE; to put it in the middle of the frame
    // the picture has to move the OTHER way, by the zoomed distance from centre.
    let w1 = 1, h1 = 1;
    if (ctx.clipW > 0 && ctx.clipH > 0 && ctx.canvasW > 0 && ctx.canvasH > 0) {
        const fit = Math.min(ctx.canvasW / ctx.clipW, ctx.canvasH / ctx.clipH);
        w1 = (ctx.clipW * fit) / ctx.canvasW;
        h1 = (ctx.clipH * fit) / ctx.canvasH;
    }
    const spanX = w1 * s, spanY = h1 * s;
    let x = 0.5 - (focusX - 0.5) * spanX;
    let y = 0.5 - (focusY - 0.5) * spanY;

    // Keep the picture covering the canvas rather than panning off its edge.
    const halfX = spanX / 2, halfY = spanY / 2;
    x = halfX >= 0.5 ? Math.max(1 - halfX, Math.min(halfX, x)) : 0.5;
    y = halfY >= 0.5 ? Math.max(1 - halfY, Math.min(halfY, y)) : 0.5;
    return { x: x, y: y };
}
