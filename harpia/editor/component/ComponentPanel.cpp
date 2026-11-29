#include "ComponentPanel.hpp"

#include "../../ui/SearchPicker.hpp"
#include "../../ui/UiIcons.hpp"
#include "../../ui/UiText.hpp"
#include "../ParamSlider.hpp"
#include "ComponentRegistry.hpp"
#include "ComponentPresets.hpp"

#include <QCheckBox>
#include <QComboBox>
#include "ui/ColorField.hpp"

#include <QColorDialog>
#include <QSpinBox>
#include <QFormLayout>
#include <QFontMetrics>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QVBoxLayout>

#include <algorithm>

namespace harpia {

// One component's widgets. Kept so pushValues() can update them in place rather
// than rebuilding and stealing the focus from whoever is typing.
struct ComponentPanel::Row {
	struct HexField {
		QLineEdit *input;
		QStringList keys; // either one color property or the three legacy HSV properties
	};

	QFrame *box = nullptr;
	QCheckBox *enabled = nullptr;
	QString typeId;
	int ordinal = 0;
	bool pinned = false;
	QVector<QString> keys;
	QVector<ParamSlider *> sliders; // null for a non-float property
	QVector<QCheckBox *> checks;    // null for a non-bool property
	QVector<QPushButton *> swatches; // null for a non-colour property
	QVector<HexField> hexFields;
	QVector<QComboBox *> combos;     // null for a non-choice property
	QVector<QPushButton *> keyBtns;
	QVector<QLabel *> labels;
	QSpinBox *inMs = nullptr;  // ramp-in time; null on pinned rows
	QSpinBox *outMs = nullptr;
	QLabel *footer = nullptr;
};

namespace {

QColor propertyColor(const QVariant &value)
{
	return value.canConvert<QColor>() ? value.value<QColor>() : QColor::fromRgba(QRgb(value.toUInt()));
}

// Paint a swatch button with the colour it stands for, and remember that colour
// on the widget so the picker can open on it. A mixed selection -- two clips
// with different colours -- shows a dash rather than one of them, matching what
// the sliders do.
void setSwatchColor(QPushButton *b, const ComponentPanel::Mixed &m)
{
	if (!b)
		return;
	if (m.mixed) {
		paintMixedSwatch(b);
		return;
	}
	const QColor c = propertyColor(m.value);
	// No hex on the face: these rows are narrow and already labelled. (A
	// chequer under a translucent colour would be better still, but the panel
	// is dark and flat and that is one more thing to keep in step with it.)
	paintColorSwatch(b, c, /*showHex=*/false);
}

QColor hexFieldColor(const QMap<QString, ComponentPanel::Mixed> &values, const QStringList &keys)
{
	for (const QString &key : keys) {
		const auto value = values.constFind(key);
		if (value == values.cend() || value->mixed)
			return {};
	}
	if (keys.size() == 1)
		return propertyColor(values.value(keys.front()).value);
	const auto channel = [&](int index) { return std::clamp(values.value(keys[index]).value.toFloat(), 0.0f, 1.0f); };
	return QColor::fromHsvF(channel(0), channel(1), channel(2));
}

QString hexColorText(const QColor &color)
{
	return color.isValid() ? color.name(color.alpha() == 255 ? QColor::HexRgb : QColor::HexArgb).toUpper()
			       : QString();
}

// How wide a property's name may get before it wraps. Narrow on purpose: the
// controls are what the eye needs to land on, and a component's own //@param
// text can be arbitrarily long.
constexpr int kPropLabelW = 116;  // no longer a cap: the width below which labels never wrap
constexpr int kPropLabelMaxW = 170; // a label longer than this wraps onto more lines

// A component's stage, shown small beside its name. Not decoration: the order
// things run in is the question people ask first, and the answer is otherwise
// invisible.
QLabel *stageBadge(Stage s, QWidget *parent)
{
	auto *l = new QLabel(QString::fromLatin1(stageName(s)), parent);
	l->setStyleSheet(QStringLiteral("color:#7f858e; font-size:%1px;").arg(uiCaptionPx()));
	l->setToolTip(QStringLiteral("Stages always run in this order: Time, Source, Transform, "
				     "Pixel, Composite, Audio — whatever order the list is in."));
	return l;
}

QPushButton *iconButton(Glyph g, const QString &tip, QWidget *parent)
{
	auto *b = new QPushButton(parent);
	b->setIcon(uiIcon(g, 11));
	b->setToolTip(tip);
	b->setFixedSize(22, 20);
	b->setFlat(true);
	return b;
}

Qt::CheckState stateOf(const ComponentPanel::Mixed &m)
{
	// Qt's third state exists for exactly this. Picking checked or unchecked
	// would be reporting one clip's answer as everyone's.
	return m.mixed ? Qt::PartiallyChecked : (m.value.toBool() ? Qt::Checked : Qt::Unchecked);
}

} // namespace

ComponentPanel::ComponentPanel(const ComponentRegistry &reg, QWidget *parent)
	: QWidget(parent), reg_(reg)
{
	auto *v = new QVBoxLayout(this);
	v->setContentsMargins(0, 6, 0, 0);
	v->setSpacing(5);

	header_ = new QLabel(QStringLiteral("Components"), this);
	header_->setStyleSheet(QStringLiteral("font-weight:bold; color:#e8eaed;"));
	v->addWidget(header_);

	loadErrors_ = new QLabel(this);
	loadErrors_->setWordWrap(true);
	loadErrors_->setStyleSheet(
		QStringLiteral("color:#e2a03f; font-size:%1px;").arg(uiCaptionPx()));
	loadErrors_->setVisible(false);
	v->addWidget(loadErrors_);

	warnings_ = new QLabel(this);
	warnings_->setWordWrap(true);
	warnings_->setStyleSheet(
		QStringLiteral("color:#e2a03f; font-size:%1px;").arg(uiCaptionPx()));
	warnings_->setVisible(false);
	v->addWidget(warnings_);

	empty_ = new QLabel(this);
	empty_->setWordWrap(true);
	empty_->setStyleSheet(QStringLiteral("color:#7f858e;"));
	v->addWidget(empty_);

	listLayout_ = new QVBoxLayout;
	listLayout_->setSpacing(6);
	v->addLayout(listLayout_);

	// Components on SOME of the selection. Named rather than drawn, because
	// there is nothing coherent to edit — but omitting them silently would let
	// the list read as the whole truth about the clips.
	notShared_ = new QLabel(this);
	notShared_->setWordWrap(true);
	notShared_->setStyleSheet(
		QStringLiteral("color:#7f858e; font-size:%1px;").arg(uiCaptionPx()));
	notShared_->setVisible(false);
	v->addWidget(notShared_);

	auto *add = new QPushButton(QStringLiteral("Add Component"), this);
	add->setToolTip(QStringLiteral("Everything a clip does is a component — built-in or one "
				       "you wrote yourself. Goes on every selected clip."));
	connect(add, &QPushButton::clicked, this, &ComponentPanel::addComponentMenu);
	v->addWidget(add);

	setView(View{});
}

bool ComponentPanel::shapeChanged(const View &next) const
{
	if (next.clipCount != view_.clipCount || next.pinned.size() != view_.pinned.size() ||
	    next.shared.size() != view_.shared.size() || next.notShared != view_.notShared)
		return true;
	for (int i = 0; i < next.pinned.size(); ++i) {
		if (next.pinned[i].typeId != view_.pinned[i].typeId ||
		    next.pinned[i].driven != view_.pinned[i].driven)
			return true;
		// Whether a property is MIXED changes the control, not just its value:
		// an em dash is a different thing on screen from a number, so the row
		// has to be rebuilt rather than refreshed.
		for (auto it = next.pinned[i].values.cbegin(); it != next.pinned[i].values.cend(); ++it)
			if (it->mixed != view_.pinned[i].values.value(it.key()).mixed)
				return true;
	}
	for (int i = 0; i < next.shared.size(); ++i) {
		const SharedComponent &a = next.shared[i];
		const SharedComponent &b = view_.shared[i];
		if (a.typeId != b.typeId || a.ordinal != b.ordinal || a.keyedHere != b.keyedHere ||
		    a.actionLabels != b.actionLabels ||
		    a.enabled.mixed != b.enabled.mixed || a.inMs.mixed != b.inMs.mixed ||
		    a.outMs.mixed != b.outMs.mixed || a.values.size() != b.values.size())
			return true;
		for (auto it = a.values.cbegin(); it != a.values.cend(); ++it) {
			const auto previous = b.values.constFind(it.key());
			if (previous == b.values.cend() || it->mixed != previous->mixed)
				return true;
		}
	}
	return false;
}

void ComponentPanel::setView(const View &v)
{
	const bool structural = shapeChanged(v);
	view_ = v;
	if (structural)
		rebuild();
	else
		pushValues();

	header_->setText(v.clipCount > 1
				 ? QStringLiteral("Components  ·  %1 clips selected").arg(v.clipCount)
				 : QStringLiteral("Components"));
	loadErrors_->setText(v.loadErrors.join(QChar('\n')));
	loadErrors_->setVisible(!v.loadErrors.isEmpty());
	warnings_->setText(v.warnings.join(QChar('\n')));
	warnings_->setVisible(!v.warnings.isEmpty());
	empty_->setText(QStringLiteral("These clips have no components in common. Adding "
				      "one puts it on all of them."));
	empty_->setVisible(v.shared.isEmpty() && v.notShared.isEmpty() && v.clipCount > 1);
	notShared_->setText(
		v.notShared.isEmpty()
			? QString()
			: QStringLiteral("Not shared — on some of these clips but not all, so "
					 "there is nothing coherent to edit here: %1")
				  .arg(v.notShared.join(QStringLiteral(", "))));
	notShared_->setVisible(!v.notShared.isEmpty());
}

ComponentPanel::Row *ComponentPanel::makeRow(const QString &typeId, int ordinal,
					     const QMap<QString, Mixed> &values,
					     const Mixed *enabled, const QStringList &driven,
					     const QString &drivenTip, const QStringList &keyedHere,
					     bool pinned, bool canUp, bool canDown, const Mixed *inMs,
					     const Mixed *outMs)
{
	const ComponentType *type = reg_.find(typeId);

	auto *row = new Row;
	row->typeId = typeId;
	row->ordinal = ordinal;
	row->pinned = pinned;
	row->box = new QFrame(this);
	row->box->setFrameShape(QFrame::StyledPanel);
	row->box->setStyleSheet(
		QStringLiteral("QFrame{border:1px solid #3a3f47; border-radius:4px;}"));
	auto *bv = new QVBoxLayout(row->box);
	bv->setContentsMargins(6, 4, 6, 6);
	bv->setSpacing(4);

	auto *head = new QHBoxLayout;
	head->setSpacing(4);

	if (!pinned && enabled) {
		row->enabled = new QCheckBox(row->box);
		row->enabled->setTristate(enabled->mixed);
		row->enabled->setCheckState(stateOf(*enabled));
		row->enabled->setToolTip(
			enabled->mixed
				? QStringLiteral("Some of these clips have it on and some off. "
						 "Clicking sets them all the same.")
				: QStringLiteral("Turn this off without losing its settings."));
		connect(row->enabled, &QCheckBox::clicked, this, [this, typeId, ordinal](bool on) {
			if (syncing_)
				return;
			emit componentEnableChanged(typeId, ordinal, on);
		});
		head->addWidget(row->enabled);
	}

	auto *name = new QLabel(type ? type->displayName : QStringLiteral("Missing: %1").arg(typeId),
				row->box);
	name->setStyleSheet(QStringLiteral("border:none; font-weight:bold; color:%1;")
				    .arg(type ? QStringLiteral("#e8eaed") : QStringLiteral("#e2a03f")));
	if (!type)
		name->setToolTip(QStringLiteral(
			"This project uses a component that is not installed here. Its settings "
			"are kept and saved back unchanged, so nothing is lost — it just cannot "
			"render on this machine."));
	else if (pinned)
		name->setToolTip(type->help + QStringLiteral("\n\nEvery clip has one, so this row "
							     "cannot be removed or reordered."));
	else if (!type->help.isEmpty())
		name->setToolTip(type->help);
	head->addWidget(name, 1);
	if (type)
		head->addWidget(stageBadge(type->stage, row->box));

	if (pinned) {
		auto *more = iconButton(Glyph::ChevronDown, QStringLiteral("Save or apply presets…"), row->box);
		connect(more, &QPushButton::clicked, this,
			[this, typeId] { componentMenu(typeId, -1); });
		head->addWidget(more);
		for (QWidget *w : {static_cast<QWidget *>(name), static_cast<QWidget *>(row->box)}) {
			w->setContextMenuPolicy(Qt::CustomContextMenu);
			connect(w, &QWidget::customContextMenuRequested, this,
				[this, typeId](const QPoint &) { componentMenu(typeId, -1); });
		}
	}
	if (!pinned) {
		auto *up = iconButton(Glyph::ArrowUp, QStringLiteral("Move up"), row->box);
		up->setEnabled(canUp);
		connect(up, &QPushButton::clicked, this,
			[this, typeId, ordinal] { emit componentMoved(typeId, ordinal, -1); });
		auto *down = iconButton(Glyph::ArrowDown, QStringLiteral("Move down"), row->box);
		down->setEnabled(canDown);
		connect(down, &QPushButton::clicked, this,
			[this, typeId, ordinal] { emit componentMoved(typeId, ordinal, 1); });
		auto *more = iconButton(Glyph::ChevronDown,
					QStringLiteral("Presets, reset, copy, paste, duplicate…"), row->box);
		connect(more, &QPushButton::clicked, this,
			[this, typeId, ordinal] { componentMenu(typeId, ordinal); });
		// Right-click on the name (or anywhere on the header) opens the same
		// menu, at the pointer.
		for (QWidget *w : {static_cast<QWidget *>(name), static_cast<QWidget *>(row->box)}) {
			w->setContextMenuPolicy(Qt::CustomContextMenu);
			connect(w, &QWidget::customContextMenuRequested, this,
				[this, typeId, ordinal](const QPoint &) { componentMenu(typeId, ordinal); });
		}
		auto *del = iconButton(Glyph::Cross, QStringLiteral("Remove this component"), row->box);
		connect(del, &QPushButton::clicked, this,
			[this, typeId, ordinal] { emit componentRemoved(typeId, ordinal); });
		head->addWidget(up);
		head->addWidget(down);
		head->addWidget(more);
		head->addWidget(del);
	}
	bv->addLayout(head);

	if (type && !type->props.isEmpty()) {
		auto *form = new QFormLayout;
		form->setHorizontalSpacing(8);
		form->setRowWrapPolicy(QFormLayout::DontWrapRows);
		form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
		form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
		form->setVerticalSpacing(3);
		const bool solid = typeId == QLatin1String("harpia.shader.solid");
		const bool gradient = typeId == QLatin1String("harpia.shader.gradient");
		const auto makeHexInput = [this, row, typeId, ordinal](const QString &label, const QStringList &keys) {
			auto *input = new QLineEdit(row->box);
			input->setObjectName(QStringLiteral("componentHexColor_") + keys.front());
			input->setAccessibleName(label);
			input->setFixedHeight(20);
			input->setMaximumWidth(112);
			input->setToolTip(keys.size() == 1 ? QStringLiteral("Enter #RRGGBB or #AARRGGBB (alpha first).")
						   : QStringLiteral("Enter #RRGGBB to set hue, saturation and brightness."));
			row->hexFields.append({input, keys});
			connect(input, &QLineEdit::editingFinished, this, [this, input, typeId, ordinal, keys]() {
				if (syncing_ || previewing_ || !input->isModified())
					return;
				QString text = input->text().trimmed();
				if (!text.startsWith(QLatin1Char('#')))
					text.prepend(QLatin1Char('#'));
				const QString current = input->property("modelHexColor").toString();
				input->setText(current);
				input->setModified(false);
				const bool rgbProperty = keys.size() == 1;
				if (text.size() != 7 && !(rgbProperty && text.size() == 9))
					return;
				const QColor color = QColor::fromString(text);
				if (!color.isValid() || hexColorText(color) == current)
					return;
				if (rgbProperty) {
					emit propertiesEdited(typeId, ordinal, {{keys.front(), color}});
				} else {
					emit propertiesEdited(typeId, ordinal, {{keys[0], std::max(0.0f, color.hsvHueF())},
								 {keys[1], color.hsvSaturationF()}, {keys[2], color.valueF()}});
				}
			});
			return input;
		};
		const auto addLegacyHex = [&](const QString &label, const QString &suffix) {
			const PropDef *color = defFor(*type, QStringLiteral("uColor") + suffix);
			if (color && color->type == PropType::Color && !color->hidden)
				return;
			const QStringList keys{QStringLiteral("uHue") + suffix, QStringLiteral("uSat") + suffix,
					       QStringLiteral("uVal") + suffix};
			for (const QString &key : keys) {
				const PropDef *def = defFor(*type, key);
				if (!def || def->type != PropType::Float)
					return;
			}
			auto *caption = new QLabel(label, row->box);
			caption->setStyleSheet(QStringLiteral("border:none; font-size:%1px; color:#c8ccd4;").arg(uiCaptionPx()));
			form->addRow(caption, makeHexInput(label, keys));
		};
		if (solid)
			addLegacyHex(QStringLiteral("Color hex"), QString());
		if (gradient) {
			addLegacyHex(QStringLiteral("Color A hex"), QStringLiteral("A"));
			addLegacyHex(QStringLiteral("Color B hex"), QStringLiteral("B"));
		}
		for (const PropDef &d : type->props) {
			if (d.hidden)
				continue;
			row->keys.append(d.key);
			const Mixed m = values.value(d.key);
			QWidget *control = nullptr;
			ParamSlider *slider = nullptr;
			QCheckBox *check = nullptr;
			QComboBox *combo = nullptr;
			QPushButton *swatch = nullptr;

			if (d.type == PropType::Color) {
				// One swatch instead of three sliders somebody has to convert
				// in their head. The picker is opened NON-modal and wired to
				// currentColorChanged, so the frame behind it repaints while
				// the mouse is still down in the colour wheel -- which is the
				// only way to choose a colour against the actual footage
				// rather than against a memory of it.
				swatch = new QPushButton(row->box);
				swatch->setFixedHeight(20);
				swatch->setCursor(Qt::PointingHandCursor);
				setSwatchColor(swatch, m);
				const QString tid = typeId;
				connect(swatch, &QPushButton::clicked, this,
					[this, tid, ordinal, key = d.key, swatch]() {
						const QColor start =
							swatch->property("harpiaColor").value<QColor>();
						auto *dlg = new QColorDialog(start.isValid() ? start
											     : Qt::white,
									     this);
						dlg->setAttribute(Qt::WA_DeleteOnClose);
						dlg->setOption(QColorDialog::ShowAlphaChannel, true);
						dlg->setModal(false);
						// Always the property signal, never the pinned one:
						// pinnedEdited carries a double because the pinned
						// rows are the clip's own pose and speed, and a
						// colour is not one of those.
						const auto push = [this, tid, ordinal, key](const QColor &c) {
							if (syncing_ || !c.isValid())
								return;
							emit propertyEdited(tid, ordinal, key, c);
						};
						connect(dlg, &QColorDialog::currentColorChanged, this, push);
						// Cancel puts back what was there: a live preview that
						// leaves the last hovered colour behind is a preview
						// that edits by accident.
						connect(dlg, &QColorDialog::rejected, this,
							[push, start]() { push(start); });
						dlg->show();
					});
				control = swatch;
			} else if (d.type == PropType::Bool) {
				check = new QCheckBox(row->box);
				check->setTristate(m.mixed);
				check->setCheckState(stateOf(m));
				connect(check, &QCheckBox::clicked, this,
					[this, typeId, ordinal, key = d.key](bool on) {
						if (syncing_)
							return;
						emit propertyEdited(typeId, ordinal, key, on);
					});
				control = check;
			} else if (d.type == PropType::Choice) {
				// A dropdown of the option NAMES. The value stored is the
				// index, but an index is not something the user should ever
				// have to know -- a spin box reading "1" for "Words" is a
				// setting you have to guess at.
				combo = new QComboBox(row->box);
				combo->addItems(d.choices);
				if (m.mixed) {
					// A selection that disagrees shows a dash it can be moved
					// off, not one member's answer presented as everyone's.
					combo->insertItem(0, QStringLiteral("—"));
					combo->setCurrentIndex(0);
				} else {
					combo->setCurrentIndex(
						std::clamp(m.value.toInt(), 0, int(d.choices.size()) - 1));
				}
				connect(combo, &QComboBox::activated, this,
					[this, typeId, ordinal, key = d.key, mixed = m.mixed,
					 combo](int idx) {
						if (syncing_)
							return;
						// Past the dash, when there was one.
						const int v = mixed ? idx - 1 : idx;
						if (v < 0)
							return;
						combo->removeItem(0); // it stops being mixed now
						emit propertyEdited(typeId, ordinal, key, v);
					});
				control = combo;
			} else {
				// An Int is a count or a choice; three decimals on one reads
				// as a broken float control.
				slider = new ParamSlider(d.min, d.max,
							 d.type == PropType::Int ? 0 : 3, row->box);
				if (m.mixed)
					slider->setMixed();
				else
					slider->setValue(m.value.toDouble());
				const QString tid = typeId;
				connect(slider, &ParamSlider::valueChanged, this,
					[this, tid, ordinal, key = d.key, pinned](double v) {
						if (syncing_)
							return;
						if (pinned)
							emit pinnedEdited(tid, key, v);
						else
							emit propertyEdited(tid, ordinal, key, v);
					});
				control = slider;
			}
			row->sliders.append(slider);
			row->checks.append(check);
			row->swatches.append(swatch);
			row->combos.append(combo);
			if (!d.help.isEmpty())
				control->setToolTip(d.help);

			QPushButton *kb = nullptr;
			// Bools included. A switch that turns on partway through a clip is a
		// normal thing to want -- an invert that kicks in, a mask that stops
		// cutting -- and it holds between keys rather than interpolating, so
		// there is nothing ambiguous about keying one.
		//
		// Pinned rows are still excluded, but not because they cannot animate:
		// they are the clip's OWN pose and speed, which have their own keyframe
		// editor. Two ways to key the same channel would be two sets of keys.
		if (!pinned && d.keyframeable) {
				const bool here = keyedHere.contains(d.key);
				kb = iconButton(Glyph::Diamond,
						QStringLiteral("Key this value at the playhead "
							       "(again to remove)"),
						row->box);
				kb->setIcon(uiIcon(Glyph::Diamond, 11,
						   here ? QColor(0xe5, 0x48, 0x4d) : QColor()));
				connect(kb, &QPushButton::clicked, this,
					[this, typeId, ordinal, key = d.key] {
						emit keyframeToggled(typeId, ordinal, key);
					});
			}
			row->keyBtns.append(kb);

			auto *cell = new QWidget(row->box);
			auto *ch = new QHBoxLayout(cell);
			ch->setContentsMargins(0, 0, 0, 0);
			ch->setSpacing(3);
			ch->addWidget(control, 1);
			if (swatch && (solid || gradient))
				ch->addWidget(makeHexInput(d.label + QStringLiteral(" hex"), {d.key}));
			if (kb)
				ch->addWidget(kb);

			// A script that computes this channel makes the box a starting
			// point (it reads it as ctx.base), not the framing on screen.
			const bool isDriven = driven.contains(d.key);
			auto *lbl = new QLabel(isDriven ? d.label + QStringLiteral("  (script)") : d.label,
					       row->box);
			// Small, and bounded. A script or shader writes its own //@param
			// labels and they can be a sentence -- "Focus X (0 = left, 1 =
			// right)" -- which at body size pushed the label column wider than
			// the controls it names. Wrapped to a narrow column instead of
			// elided, so nothing is hidden behind a tooltip nobody hovers.
			// Every label is shown in full. One that fits on a line gets
			// exactly that width and never wraps -- a wrapped label in a
			// form row was cut off at the row's height, so "In offset (ms)"
			// read as "In / offset / (m". Only a long script label wraps,
			// at a wider column, and is given the height its lines need.
			{
				QFont lf = lbl->font();
				lf.setPixelSize(uiCaptionPx());
				const QFontMetrics fm(lf);
				const int natural = fm.horizontalAdvance(lbl->text()) + 6;
				if (natural <= kPropLabelMaxW) {
					lbl->setWordWrap(false);
					lbl->setMinimumWidth(std::max(natural, std::min(kPropLabelW, natural)));
				} else {
					lbl->setWordWrap(true);
					lbl->setFixedWidth(kPropLabelMaxW);
					const QRect br = fm.boundingRect(QRect(0, 0, kPropLabelMaxW - 6, 10000),
									 Qt::TextWordWrap, lbl->text());
					lbl->setMinimumHeight(br.height() + 4);
				}
				lbl->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Minimum);
			}
			lbl->setStyleSheet(
				QStringLiteral("border:none; font-size:%1px; color:%2;")
					.arg(uiCaptionPx())
					.arg(isDriven ? QStringLiteral("#ffd44f")
						      : QStringLiteral("#c8ccd4")));
			// The tooltip carries the label AND its help, so a wrapped or
			// abbreviated name is still readable in full somewhere.
			QString tip = d.label;
			if (!d.help.isEmpty())
				tip += QStringLiteral("\n\n") + d.help;
			if (isDriven)
				tip = drivenTip;
			lbl->setToolTip(tip);
			row->labels.append(lbl);
			form->addRow(lbl, cell);
		}
		bv->addLayout(form);
	}

	if (pinned) {
		// Keep this widget even when empty so informational updates never
		// rebuild the controls under the user's cursor or keyboard focus.
		row->footer = new QLabel(row->box);
		if (typeId == QStringLiteral("harpia.speed"))
			row->footer->setObjectName(QStringLiteral("componentSpeedDuration"));
		row->footer->setWordWrap(true);
		row->footer->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
		row->footer->setStyleSheet(QStringLiteral("border:none; color:#9aa0a8; font-size:%1px;").arg(uiCaptionPx()));
		row->footer->hide();
		bv->addWidget(row->footer);
	}

	// In / Out ramp times, under the properties and above the actions. Every
	// component gets these -- they are a property of BEING a component, like
	// the enable box, not something a type opts into. Both 0 (the default)
	// means "just on", which is what every component did before they existed.
	if (!pinned && inMs && outMs) {
		auto *th = new QHBoxLayout;
		th->setContentsMargins(0, 2, 0, 0);
		th->setSpacing(4);
		const auto makeBox = [&](const Mixed &m, const QString &tip) {
			auto *sp = new QSpinBox(row->box);
			sp->setRange(0, 600000); // up to ten minutes of ramp
			sp->setSuffix(QStringLiteral(" ms"));
			sp->setSpecialValueText(QStringLiteral("0 — instant"));
			sp->setSingleStep(50);
			sp->setToolTip(tip);
			if (m.mixed) {
				// The em-dash convention the rest of this panel uses for a
				// value the selection disagrees about.
				sp->setSpecialValueText(QStringLiteral("—"));
				sp->setValue(0);
			} else {
				sp->setValue(m.value.toInt());
			}
			return sp;
		};
		auto *inLbl = new QLabel(QStringLiteral("In"), row->box);
		inLbl->setStyleSheet(QStringLiteral("border:none; color:#9aa0a8;"));
		row->inMs = makeBox(*inMs,
				    QStringLiteral("Fade this component in over this long, from the "
						   "start of the clip. 0 = on immediately."));
		auto *outLbl = new QLabel(QStringLiteral("Out"), row->box);
		outLbl->setStyleSheet(QStringLiteral("border:none; color:#9aa0a8;"));
		row->outMs = makeBox(*outMs,
				     QStringLiteral("Fade it back out over this long, ending at the "
						    "end of the clip. 0 = on until the end."));
		th->addWidget(inLbl);
		th->addWidget(row->inMs, 1);
		th->addWidget(outLbl);
		th->addWidget(row->outMs, 1);
		bv->addLayout(th);

		// -1 for the box that did not change: the window then leaves that side
		// alone, which is the only way a mixed selection can have one side
		// edited without the other being flattened to whatever this box shows.
		connect(row->inMs, QOverload<int>::of(&QSpinBox::valueChanged), this,
			[this, typeId, ordinal](int v) {
				if (!syncing_)
					emit componentTimingChanged(typeId, ordinal, v, -1);
			});
		connect(row->outMs, QOverload<int>::of(&QSpinBox::valueChanged), this,
			[this, typeId, ordinal](int v) {
				if (!syncing_)
					emit componentTimingChanged(typeId, ordinal, -1, v);
			});
	}

	// The component's own buttons, under its properties. A component declares
	// these; the panel does not know what any of them mean, which is what lets a
	// user-written one have them too.
	if (type && !type->actions.isEmpty()) {
		auto *ah = new QHBoxLayout;
		ah->setContentsMargins(0, 2, 0, 0);
		ah->setSpacing(4);
		QMap<QString, QString> labels;
		for (const SharedComponent &sc : view_.shared)
			if (sc.typeId == typeId && sc.ordinal == ordinal)
				labels = sc.actionLabels;
		for (const ComponentAction &a : type->actions) {
			auto *b = new QPushButton(labels.value(a.id, a.label), row->box);
			b->setStyleSheet(QStringLiteral("padding:3px 8px;"));
			if (!a.help.isEmpty())
				b->setToolTip(a.help);
			connect(b, &QPushButton::clicked, this,
				[this, typeId, ordinal, id = a.id] {
					emit actionInvoked(typeId, ordinal, id);
				});
			ah->addWidget(b);
		}
		ah->addStretch(1);
		bv->addLayout(ah);
	}

	listLayout_->addWidget(row->box);
	return row;
}

void ComponentPanel::rebuild()
{
	for (Row *r : rows_) {
		for (const Row::HexField &field : r->hexFields)
			field.input->blockSignals(true);
		// Orphan it BEFORE queueing the delete. A rebuild is usually triggered
		// from inside one of these widgets' own signals, so it cannot be
		// deleted outright -- but a deleteLater'd widget stays a child until
		// the event loop gets round to it, and until then it is still found by
		// findChildren, still laid out, and still showing the value it had.
		r->box->setParent(nullptr);
		r->box->hide();
		r->box->deleteLater();
		delete r;
	}
	rows_.clear();

	for (const PinnedRow &p : view_.pinned)
		rows_.append(makeRow(p.typeId, 0, p.values, nullptr, p.driven, p.drivenTip, {},
				     /*pinned=*/true, false, false));
	for (int i = 0; i < view_.shared.size(); ++i) {
		const SharedComponent &c = view_.shared[i];
		rows_.append(makeRow(c.typeId, c.ordinal, c.values, &c.enabled, {}, QString(),
				     c.keyedHere, /*pinned=*/false, i > 0,
				     i + 1 < view_.shared.size(), &c.inMs, &c.outMs));
	}
	pushValues();
	applyPreviewStyle(); // a rebuild makes new widgets; the state outlives them
}

void ComponentPanel::setAllowedKinds(unsigned kinds)
{
	allowedKinds_ = kinds ? kinds : unsigned(ClipKindAll);
}

void ComponentPanel::setClipboard(const QString &typeId, const QString &label, unsigned kinds)
{
	clipTypeId_ = typeId;
	clipLabel_ = label;
	clipKinds_ = kinds ? kinds : unsigned(ClipKindAll);
}

void ComponentPanel::setPreviewing(bool on)
{
	if (previewing_ == on)
		return;
	previewing_ = on;
	applyPreviewStyle();
}

void ComponentPanel::applyPreviewStyle()
{
	// The VALUE controls only. The component's own enable box, its arrows and
	// its remove button are not readings of an instant -- they belong to the
	// clip whatever frame you are looking at -- and greying the whole panel
	// would read as "the Inspector has stopped working" rather than as "these
	// numbers are from the frame under your pointer".
	for (Row *r : rows_) {
		if (!r)
			continue;
		for (ParamSlider *s : r->sliders)
			if (s)
				s->setEnabled(!previewing_);
		for (QCheckBox *c : r->checks)
			if (c)
				c->setEnabled(!previewing_);
		for (QPushButton *b : r->swatches)
			if (b)
				b->setEnabled(!previewing_);
		for (const Row::HexField &field : r->hexFields)
			field.input->setReadOnly(previewing_);
		for (QComboBox *c : r->combos)
			if (c)
				c->setEnabled(!previewing_);
		// The keyframe diamond writes AT THE PLAYHEAD, which is not the frame
		// being shown -- so while previewing it would key the wrong instant.
		for (QPushButton *b : r->keyBtns)
			if (b)
				b->setEnabled(!previewing_);
		for (QLabel *l : r->labels)
			if (l) {
				QFont f = l->font();
				f.setItalic(previewing_);
				l->setFont(f);
			}
	}
}

void ComponentPanel::pushValues()
{
	syncing_ = true;
	auto apply = [](Row *r, const QMap<QString, Mixed> &values, const Mixed *enabled,
			const Mixed *inMs = nullptr, const Mixed *outMs = nullptr) {
		if (r->enabled && enabled) {
			r->enabled->setTristate(enabled->mixed);
			r->enabled->setCheckState(stateOf(*enabled));
		}
		// Ramp times refresh in place like everything else here, so typing in
		// one box is not interrupted by a rebuild.
		const auto pushTime = [](QSpinBox *sp, const Mixed *m) {
			if (!sp || !m)
				return;
			sp->setSpecialValueText(m->mixed ? QStringLiteral("—")
							 : QStringLiteral("0 — instant"));
			sp->setValue(m->mixed ? 0 : m->value.toInt());
		};
		pushTime(r->inMs, inMs);
		pushTime(r->outMs, outMs);
		for (const Row::HexField &field : r->hexFields) {
			const QString text = hexColorText(hexFieldColor(values, field.keys));
			field.input->setProperty("modelHexColor", text);
			if (!field.input->hasFocus() || !field.input->isModified()) {
				field.input->setPlaceholderText(text.isEmpty() ? QStringLiteral("—") : QString());
				if (field.input->text() != text)
					field.input->setText(text);
			}
		}
		for (int i = 0; i < r->keys.size(); ++i) {
			const Mixed m = values.value(r->keys[i]);
			if (r->sliders[i]) {
				if (m.mixed)
					r->sliders[i]->setMixed();
				else
					r->sliders[i]->setValue(m.value.toDouble());
			}
			if (r->checks[i]) {
				r->checks[i]->setTristate(m.mixed);
				r->checks[i]->setCheckState(stateOf(m));
			}
			if (r->swatches[i])
				setSwatchColor(r->swatches[i], m);
			if (r->combos[i] && !m.mixed) {
				// Past the "—" entry a mixed row is still showing, if it has
				// one: the index in the model is not the index in the list.
				const int off = r->combos[i]->count() > 0 &&
							r->combos[i]->itemText(0) == QStringLiteral("—")
						? 1
						: 0;
				r->combos[i]->setCurrentIndex(
					std::clamp(m.value.toInt() + off, 0, r->combos[i]->count() - 1));
			}
		}
	};
	int n = 0;
	for (const PinnedRow &p : view_.pinned)
		if (n < rows_.size()) {
			Row *row = rows_[n++];
			apply(row, p.values, nullptr);
			if (row->footer) {
				row->footer->setText(p.footer);
				row->footer->setToolTip(p.footerToolTip);
				row->footer->setVisible(!p.footer.isEmpty());
			}
		}
	for (const SharedComponent &c : view_.shared)
		if (n < rows_.size())
			apply(rows_[n++], c.values, &c.enabled, &c.inMs, &c.outMs);
	syncing_ = false;
}

void ComponentPanel::componentMenu(const QString &typeId, int ordinal)
{
	QMenu menu(this);
	menu.setObjectName(QStringLiteral("componentContextMenu"));
	// Spelling out "on all 5 clips" rather than leaving it implied: a batch
	// operation that quietly touched more than you meant is not undoable in the
	// user's head even when it is in the program's.
	const QString all = view_.clipCount > 1
				    ? QStringLiteral(" on all %1 clips").arg(view_.clipCount)
				    : QString();
	QAction *reset = nullptr;
	if (ordinal >= 0) {
		reset = new QAction(QStringLiteral("Reset to defaults") + all, &menu);
		QAction *copy = menu.addAction(QStringLiteral("Copy component"));
		QAction *paste = menu.addAction(QStringLiteral("Paste values") + all);
		QAction *dup = menu.addAction(QStringLiteral("Duplicate") + all);
		connect(reset, &QAction::triggered, this,
			[this, typeId, ordinal] { emit componentReset(typeId, ordinal); });
		connect(copy, &QAction::triggered, this,
			[this, typeId, ordinal] { emit componentCopied(typeId, ordinal); });
		connect(paste, &QAction::triggered, this,
			[this, typeId, ordinal] { emit componentPasted(typeId, ordinal); });
		connect(dup, &QAction::triggered, this,
			[this, typeId, ordinal] { emit componentDuplicated(typeId, ordinal); });
		menu.addSeparator();
	}
	auto *presetMenu = menu.addMenu(QStringLiteral("Presets"));
	presetMenu->setObjectName(QStringLiteral("componentPresetsMenu"));
	auto *save = presetMenu->addAction(QStringLiteral("Save as preset…"));
	save->setObjectName(QStringLiteral("saveComponentPreset"));
	save->setToolTip(view_.clipCount > 1
		? QStringLiteral("Save the primary clip's settings and animation for use in any project.")
		: QStringLiteral("Save these settings and animation for use in any project."));
	connect(save, &QAction::triggered, this,
		[this, typeId, ordinal] { emit componentPresetSaveRequested(typeId, ordinal); });
	QString error;
	QVector<component_presets::Preset> presets;
	for (const auto &preset : component_presets::Store().load(&error))
		if (preset.component.value(QStringLiteral("type")).toString() == typeId)
			presets.append(preset);
	// Apply and delete are flat sections, not another pair of nested menus.
	// Every context-menu command stays within one submenu of the root.
	presetMenu->addSection(QStringLiteral("Apply preset") + all);
	for (const auto &preset : presets) {
		auto *use = presetMenu->addAction(preset.name);
		use->setObjectName(QStringLiteral("applyComponentPreset"));
		use->setData(preset.id);
		connect(use, &QAction::triggered, this,
			[this, id = preset.id, typeId, ordinal] {
				emit componentPresetApplied(id, typeId, ordinal);
			});
	}
	if (presets.isEmpty()) {
		presetMenu->addAction(error.isEmpty() ? QStringLiteral("No saved presets")
						    : QStringLiteral("Could not read presets"))->setEnabled(false);
		presetMenu->setToolTip(error);
	} else {
		presetMenu->addSection(QStringLiteral("Delete preset"));
		for (const auto &preset : presets) {
			auto *del = presetMenu->addAction(QStringLiteral("Delete “%1”…").arg(preset.name));
			del->setObjectName(QStringLiteral("deleteComponentPreset"));
			del->setData(preset.id);
			connect(del, &QAction::triggered, this,
				[this, id = preset.id] { emit componentPresetDeleteRequested(id); });
		}
	}
	if (reset) {
		menu.addSeparator();
		menu.addAction(reset);
	}
	menu.exec(QCursor::pos());
}

void ComponentPanel::addComponentMenu()
{
	// A searchable list in the shape of Unity's Add Component: folders by
	// category until you type, then everything that matches, best first.
	// Every registered type that fits the selection is in it -- built-ins,
	// scripts, shaders -- one list, one search. Paste, when it applies, is
	// pinned above the folders: it is the "do this now" entry.
	QVector<PickItem> items;
	if (!clipTypeId_.isEmpty() && (allowedKinds_ & ~clipKinds_) == 0u) {
		PickItem paste;
		paste.id = QStringLiteral("paste:");
		paste.name = QStringLiteral("Paste %1").arg(clipLabel_);
		paste.pinned = true;
		items.append(paste);
	}
	for (const ComponentType &t : reg_.all()) {
		if (!t.addable)
			continue; // every clip already has one
		// Only what applies to EVERY selected clip: allowedKinds_ is the OR of
		// the kinds in the selection, so what is offered has to cover all of
		// them. A Typing effect on a video is not a mistake the user should
		// have to discover by adding it and watching nothing happen -- and with
		// a caption and a video both selected, offering it would mean adding a
		// component to one of them and not the other.
		if ((allowedKinds_ & ~t.clipKinds) != 0u)
			continue;
		PickItem pi;
		pi.id = t.id;
		pi.name = t.displayName;
		pi.category = t.category;
		items.append(pi);
	}
	QString error;
	const auto presets = component_presets::Store().load(&error);
	for (const auto &preset : presets) {
		const QString typeId = preset.component.value(QStringLiteral("type")).toString();
		const ComponentType *type = reg_.find(typeId);
		if (!type || (allowedKinds_ & ~type->clipKinds) != 0u)
			continue;
		// A Speed preset has no effect on a selection of freely timed clips.
		if (typeId == QLatin1String("harpia.speed") &&
		    std::none_of(view_.pinned.cbegin(), view_.pinned.cend(), [&](const PinnedRow &p) {
			return p.typeId == typeId;
		    }))
			continue;
		PickItem item;
		item.id = QStringLiteral("preset:") + preset.id;
		item.name = QStringLiteral("%1 (%2)").arg(preset.name, type->displayName);
		item.category = QStringLiteral("Presets");
		items.append(item);
	}
	if (items.isEmpty()) {
		QMenu menu(this);
		menu.addAction(QStringLiteral("No components registered"))->setEnabled(false);
		menu.exec(QCursor::pos());
		return;
	}
	const QString chosen = SearchPicker::pick(items, QCursor::pos(), this);
	if (chosen.isEmpty())
		return;
	if (chosen == QStringLiteral("paste:"))
		emit componentPasteRequested();
	else if (chosen.startsWith(QLatin1String("preset:")))
		emit componentPresetApplied(chosen.mid(7), QString(), -1);
	else
		emit componentAdded(chosen);
}

} // namespace harpia
