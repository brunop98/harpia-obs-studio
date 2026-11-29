#include "ComponentStack.hpp"

#include "ComponentEnvelope.hpp"
#include "KeyPressZoom.hpp"
#include "../shader/GpuFx.hpp"

#include <QImage>
#include <QPainter>

namespace harpia {

ComponentStack::ComponentStack(const QVector<ComponentInstance> &list, const ComponentRegistry &reg,
			       bool conflicts)
	: owned_(list)
{
	const QVector<int> order = resolveOrder(owned_, reg, &warnings_);
	if (conflicts)
		warnings_ += findConflicts(owned_, reg);
	pure_ = allPure(owned_, reg);

	entries_.reserve(order.size());
	for (int idx : order) {
		const ComponentInstance &inst = owned_[idx];
		const ComponentType *type = reg.find(inst.typeId);
		if (!type) {
			if (inst.typeId.startsWith(QLatin1String("harpia.shader.")))
				missingShaders_.append(idx);
			continue; // already reported by resolveOrder; nothing to run
		}
		Entry e;
		e.index = idx;
		e.stage = type->stage;
		e.type = type;
		e.inst = &owned_[idx];
		e.impl = type->make ? std::shared_ptr<IComponent>(type->make().release()) : nullptr;
		if (e.impl)
			entries_.append(e);
		else if (inst.typeId.startsWith(QLatin1String("harpia.shader.")))
			missingShaders_.append(idx);
	}
}

bool ComponentStack::pixelStageIsPointOp() const
{
	for (const Entry &e : entries_) {
		if (e.stage != Stage::Pixel || !e.inst->enabled)
			continue;
		if (!e.type->pointOp)
			return false;
	}
	return true;
}

bool ComponentStack::run(Stage stage, const EvalContext &base, ClipState &io, QString *error) const
{
	const bool pixels = stage == Stage::Pixel || stage == Stage::Composite;
	const auto outputMissing = [&]() { return pixels && (!io.frame || io.frame->isNull()); };
	const QString missingOutput = QStringLiteral(
		"The component returned an empty image. A render-buffer allocation or image conversion may have failed.");

	// Pixel and Composite stages on the GPU: the frame is uploaded at the
	// first component that can run there, stays there through every one after
	// it that can, and comes back once -- before a component that cannot, and
	// at the end. See shader/GpuFx.hpp.
	GpuFx *gpu = nullptr;
	if (pixels && io.frame && !io.frame->isNull() &&
	    qint64(io.frame->width()) * io.frame->height() >= kGpuFxMinPixels) {
		for (const Entry &e : entries_)
			if (e.stage == stage && e.inst->enabled && e.impl->hasGpu()) {
				gpu = gpuFx();
				break;
			}
		if (gpu && gpu->active())
			gpu = nullptr; // someone further up is mid-session: stay on the CPU
	}
	bool onGpu = false;
	const Entry *lastGpuEntry = nullptr;
	const auto bringBack = [&]() {
		if (!onGpu)
			return;
		onGpu = false;
		const QImage out = gpu->end();
		if (!out.isNull())
			*io.frame = out;
		else
			io.renderError = QStringLiteral("The GPU could not read back the effect image. "
				"Try restarting the editor or updating the graphics driver; disable the effect if it still fails.");
	};
	const auto fail = [&](const Entry &e, const QString &reason) {
		// CPU evaluation already brought the frame back. Keep the failure
		// path responsible for ending any GPU session as well.
		bringBack();
		if (error) {
			const QString instance = e.inst->instanceId.isEmpty() ? QStringLiteral("unnamed")
									     : e.inst->instanceId;
			*error = QStringLiteral("%1 effect \"%2\" [%3] (instance \"%4\"): %5")
					 .arg(QString::fromLatin1(stageName(stage)),
					      e.type->displayName.isEmpty() ? e.inst->typeId : e.type->displayName,
					      e.inst->typeId, instance, reason);
		}
		return false;
	};

	for (const Entry &e : entries_) {
		if (e.stage != stage || !e.inst->enabled)
			continue;

		if (gpu && e.impl->hasGpu()) {
			const double wg = componentWeight(base.tMs, base.durMs, e.inst->inMs, e.inst->outMs);
			if (envelopeIsEmpty(wg))
				continue;
			if (!onGpu)
				onGpu = gpu->begin(*io.frame);
			if (onGpu) {
				EvalContext ctx = base;
				ctx.p = resolveProps(*e.type, *e.inst, base.tMs);
				ctx.instanceId = e.inst->instanceId;
				const bool full = envelopeIsFull(wg);
				if (!full)
					gpu->saveInput();
				if (e.impl->evaluateGpu(ctx, *gpu)) {
					lastGpuEntry = &e;
					if (!full && !gpu->mixWithSaved(1.0 - wg))
						return fail(e, QStringLiteral("The GPU could not blend the effect's fade. "
							"Try restarting the editor or disable the effect's fade."));
					continue;
				}
			}
		}
		bringBack(); // this one runs on the CPU, on the frame as it is now
		if (!io.renderError.isEmpty())
			return fail(lastGpuEntry ? *lastGpuEntry : e, io.renderError);

		// In / Out ramp. Zero on both (the default, and every project written
		// before this) yields exactly 1 and takes none of the paths below --
		// so the old behaviour is not merely preserved, it is the same code.
		EvalContext ctx = base;
		if (stage == Stage::Transform)
			restoreKeyPressZoomTiming(*e.inst, ctx);
		const double w = componentWeight(ctx.tMs, ctx.durMs, e.inst->inMs, e.inst->outMs);
		if (envelopeIsEmpty(w))
			continue; // none of this component is present yet: skip it whole

		// Properties are resolved per component per frame, not shared: two
		// instances of the same type on one clip must see their own settings.
		ctx.p = resolveProps(*e.type, *e.inst, base.tMs);
		ctx.instanceId = e.inst->instanceId;

		if (envelopeIsFull(w)) {
			e.impl->evaluate(ctx, io); // the hold: no ramp work at all
			if (!io.renderError.isEmpty())
				return fail(e, io.renderError);
			if (outputMissing())
				return fail(e, missingOutput);
			continue;
		}

		// Part-way through a ramp. Rather than asking every component what its
		// "no effect" value would be -- which nothing declares, and which a
		// third-party component would get wrong -- run it normally and
		// interpolate its EFFECT ON THE STATE back toward what the state was
		// before it. That is a true parameter ramp for poses and a cross-fade
		// for pixels, from one rule, with no per-component knowledge.
		if (stage == Stage::Transform || stage == Stage::Time) {
			const TlTransform before = io.xf;
			const double beforeScale = io.timeScale;
			e.impl->evaluate(ctx, io);
			// Lerping the resulting POSE (not the image) is what makes a
			// Transform component fade in as movement instead of as a double
			// exposure.
			const auto mix = [w](double a, double b) { return a + (b - a) * w; };
			io.xf.posX = mix(before.posX, io.xf.posX);
			io.xf.posY = mix(before.posY, io.xf.posY);
			io.xf.scale = mix(before.scale, io.xf.scale);
			io.xf.rotation = mix(before.rotation, io.xf.rotation);
			io.xf.opacity = mix(before.opacity, io.xf.opacity);
			io.timeScale = mix(beforeScale, io.timeScale);
			continue;
		}

		if (io.frame && !io.frame->isNull()) {
			// Pixel / Composite: cross-fade the component's output with its
			// input. For effects that are linear in the image -- saturation,
			// brightness, tint -- this is exactly a parameter ramp; for the
			// rest it is the sensible reading of "half applied". The copy
			// costs only during the ramp, never on the hold.
			const QImage input = io.frame->copy();
			if (input.isNull())
				return fail(e, QStringLiteral("Could not allocate the input image for the component's fade."));
			e.impl->evaluate(ctx, io);
			if (!io.renderError.isEmpty())
				return fail(e, io.renderError);
			if (outputMissing())
				return fail(e, missingOutput);
			QPainter p(io.frame);
			if (!p.isActive())
				return fail(e, QStringLiteral("Could not initialize the image painter for the component's fade."));
			p.setOpacity(1.0 - w);
			p.setCompositionMode(QPainter::CompositionMode_SourceOver);
			p.drawImage(0, 0, input); // paint the ORIGINAL back over, at 1-w
			continue;
		}

		e.impl->evaluate(ctx, io); // Audio and anything with no frame yet
		if (!io.renderError.isEmpty())
			return fail(e, io.renderError);
		if (outputMissing())
			return fail(e, missingOutput);
	}
	bringBack();
	if (!io.renderError.isEmpty() && lastGpuEntry)
		return fail(*lastGpuEntry, io.renderError);
	return true;
}

ClipState ComponentStack::evaluatePose(const EvalContext &base, const TlTransform &seed,
				       const QString *text, const QVector<ClipWordTime> *words) const
{
	ClipState st;
	st.xf = seed;
	st.frame = nullptr; // pixels do not exist yet, and the type says so
	if (text) {
		st.text = *text;
		st.textValid = true;
		if (words)
			st.words = *words;
	}
	run(Stage::Time, base, st);
	run(Stage::Source, base, st);
	run(Stage::Transform, base, st);
	return st;
}

void ComponentStack::evaluatePixels(const EvalContext &base, QImage &frame, QString *error) const
{
	if (error)
		error->clear();
	if (frame.isNull()) {
		if (error)
			*error = QStringLiteral("Cannot evaluate pixel components: the input image is empty.");
		return;
	}
	// Unknown components normally survive a project round trip untouched. An
	// enabled custom shader must also be visible as a render failure: otherwise
	// a project from another computer could export successfully without it.
	for (int index : missingShaders_) {
		const ComponentInstance &inst = owned_[index];
		if (!inst.enabled ||
		    envelopeIsEmpty(componentWeight(base.tMs, base.durMs, inst.inMs, inst.outMs)))
			continue;
		if (error)
			*error = QStringLiteral("Shader effect \"%1\" [%2] (instance \"%3\") is unavailable. "
				"Restore its .frag file in the shaders folder and reload components, "
				"or disable/remove the effect before exporting.")
				.arg(inst.typeId.mid(14), inst.typeId, inst.instanceId);
		frame = QImage();
		return;
	}
	ClipState st;
	st.frame = &frame;
	if (!run(Stage::Pixel, base, st, error) || !run(Stage::Composite, base, st, error))
		frame = QImage();
}

} // namespace harpia
