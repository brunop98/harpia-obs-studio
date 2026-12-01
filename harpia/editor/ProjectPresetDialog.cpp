#include "ProjectPresetDialog.hpp"

#include "EditorFileDialog.hpp"
#include "ExportOptionsDialog.hpp"
#include "timeline/TextStyleJson.hpp"
#include "timeline/TextStylePresets.hpp"

#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace harpia {

ProjectPresetDialog::ProjectPresetDialog(const ProjectPreset &initial, const QMap<QString, TlText> &styles,
					 bool creatingProject, QWidget *parent)
	: QDialog(parent), initial_(initial)
{
	setWindowTitle(creatingProject ? QStringLiteral("New project from preset") : QStringLiteral("Project presets"));
	resize(540, 385);
	auto *root = new QVBoxLayout(this);
	auto *picker = new QHBoxLayout;
	picker->addWidget(new QLabel(QStringLiteral("Preset"), this));
	presetList_ = new QComboBox(this);
	presetList_->setObjectName(QStringLiteral("projectPresetPicker"));
	picker->addWidget(presetList_, 1);
	auto *save = new QPushButton(QStringLiteral("Save preset…"), this);
	save->setObjectName(QStringLiteral("saveProjectPreset"));
	picker->addWidget(save);
	root->addLayout(picker);

	auto *tabs = new QTabWidget(this);
	auto page = [tabs](const QString &label) {
		auto *widget = new QWidget(tabs);
		tabs->addTab(widget, label);
		auto *form = new QFormLayout(widget);
		form->setRowWrapPolicy(QFormLayout::WrapLongRows);
		return form;
	};
	buildFormatTab(page(QStringLiteral("Video")));
	buildTextTab(page(QStringLiteral("Text")), styles);
	buildTransitionTab(page(QStringLiteral("Transitions")));
	buildTimelineTab(page(QStringLiteral("Timeline & sound")));
	root->addWidget(tabs, 1);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
	auto *apply = buttons->addButton(creatingProject ? QStringLiteral("Create project") : QStringLiteral("Apply to project"),
					QDialogButtonBox::AcceptRole);
	apply->setObjectName(QStringLiteral("applyProjectPreset"));
	apply->setDefault(true);
	connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	root->addWidget(buttons);

	connect(save, &QPushButton::clicked, this, &ProjectPresetDialog::savePreset);
	connect(presetList_, &QComboBox::activated, this, [this](int i) {
		loadPreset(i == 0 ? initial_ : presets_.value(presetList_->itemText(i)));
	});
	refreshChoices();
	loadPreset(initial_);
}

void ProjectPresetDialog::buildFormatTab(QFormLayout *form)
{
	orientation_ = new QComboBox(this);
	orientation_->setObjectName(QStringLiteral("projectPresetOrientation"));
	orientation_->addItem(QStringLiteral("Horizontal"));
	orientation_->addItem(QStringLiteral("Vertical"));
	form->addRow(QStringLiteral("Orientation"), orientation_);

	longEdge_ = new QSpinBox(this);
	shortEdge_ = new QSpinBox(this);
	for (QSpinBox *edge : {longEdge_, shortEdge_}) {
		edge->setRange(16, project_presets::kMaxCanvasSide);
		edge->setSingleStep(2);
		edge->setSuffix(QStringLiteral(" px"));
		edge->setKeyboardTracking(false);
	}
	longEdge_->setMinimum(18);
	shortEdge_->setMaximum(16);
	connect(longEdge_, &QSpinBox::valueChanged, this, [this](int value) {
		shortEdge_->setMaximum((value & ~1) - 2);
	});
	form->addRow(QStringLiteral("Long side"), longEdge_);
	form->addRow(QStringLiteral("Short side"), shortEdge_);
	fps_ = new QDoubleSpinBox(this);
	fps_->setRange(0.0, 240.0);
	fps_->setDecimals(3);
	fps_->setSpecialValueText(QStringLiteral("Match source"));
	form->addRow(QStringLiteral("Frame rate"), fps_);

	background_ = new QPushButton(this);
	connect(background_, &QPushButton::clicked, this, [this]() {
		const QColor picked = editor_dialogs::getColor(draft_.background, this, QStringLiteral("Project background"),
							      QColorDialog::DontUseNativeDialog);
		if (picked.isValid()) {
			draft_.background = picked;
			background_->setText(picked.name(QColor::HexRgb));
		}
	});
	form->addRow(QStringLiteral("Background"), background_);
	auto *exportDefaults = new QPushButton(QStringLiteral("Edit export settings…"), this);
	connect(exportDefaults, &QPushButton::clicked, this, [this]() {
		const ProjectPreset current = preset();
		ExportOptionsDialog::Context context;
		context.editDefaults = true;
		context.sourceSize = current.canvas;
		context.fps = current.fps >= 1.0 ? current.fps : 30.0;
		context.exportSettings = current.defaults.exportSettings;
		ExportOptionsDialog dialog(context, this);
		if (dialog.exec() == QDialog::Accepted)
			draft_.defaults.exportSettings = dialog.settingsForNextExport();
	});
	form->addRow(QStringLiteral("Export defaults"), exportDefaults);
}

void ProjectPresetDialog::buildTextTab(QFormLayout *form, const QMap<QString, TlText> &styles)
{
	const auto addStyle = [&](StyleControls &controls, const QString &label, const QString &id) {
		controls.styles = new QComboBox(this);
		controls.styles->addItem(QStringLiteral("Harpia default"));
		controls.styles->addItem(QStringLiteral("Preset style"));
		for (const auto &builtIn : text_style_presets::builtins())
			controls.styles->addItem(builtIn.name, textStyleToJson(builtIn.style));
		for (auto it = styles.constBegin(); it != styles.constEnd(); ++it)
			controls.styles->addItem(it.key(), textStyleToJson(it.value()));
		controls.size = new QSpinBox(this);
		controls.size->setObjectName(id);
		controls.size->setRange(0, 400);
		controls.size->setSpecialValueText(QStringLiteral("Default"));
		controls.size->setSuffix(QStringLiteral(" px"));
		form->addRow(label, controls.styles);
		form->addRow(QStringLiteral("Font size"), controls.size);
		connect(controls.styles, &QComboBox::currentIndexChanged, this, [controls]() {
			const QJsonObject style = controls.styles->currentData().toJsonObject();
			controls.size->setValue(style.value(QStringLiteral("size")).toInt());
		});
	};
	addStyle(text_, QStringLiteral("New text clips"), QStringLiteral("projectPresetTextSize"));
	addStyle(subtitles_, QStringLiteral("Generated subtitles"), QStringLiteral("projectPresetSubtitleSize"));
}

void ProjectPresetDialog::buildTransitionTab(QFormLayout *form)
{
	transition_ = new QComboBox(this);
	transition_->setObjectName(QStringLiteral("projectPresetTransition"));
	transition_->addItem(QStringLiteral("Harpia default"), -1);
	for (int i = 0; i < kTransitionTypeCount; ++i)
		transition_->addItem(QString::fromUtf8(transitionName(TransitionType(i))), i);
	form->addRow(QStringLiteral("Type"), transition_);
	easeIn_ = new QComboBox(this);
	easeOut_ = new QComboBox(this);
	for (QComboBox *ease : {easeIn_, easeOut_})
		for (int i = 0; i < kTlEaseCount; ++i)
			ease->addItem(QString::fromUtf8(tlEaseName(TlEase(i))));
	form->addRow(QStringLiteral("Incoming easing"), easeIn_);
	form->addRow(QStringLiteral("Outgoing easing"), easeOut_);
	softness_ = new QDoubleSpinBox(this);
	softness_->setRange(0.0, 1.0);
	softness_->setSingleStep(0.05);
	form->addRow(QStringLiteral("Edge softness"), softness_);
	reverse_ = new QCheckBox(QStringLiteral("Reverse direction"), this);
	form->addRow(QString(), reverse_);
	transitionMs_ = new QSpinBox(this);
	transitionMs_->setRange(0, 10000);
	transitionMs_->setSingleStep(50);
	transitionMs_->setSpecialValueText(QStringLiteral("Automatic"));
	transitionMs_->setSuffix(QStringLiteral(" ms"));
	transitionMs_->setToolTip(QStringLiteral("Starting overlap for Make transition with next clip, limited by the clip lengths."));
	form->addRow(QStringLiteral("Inserted duration"), transitionMs_);
	const auto sync = [this]() {
		const int type = transition_->currentData().toInt();
		easeIn_->setEnabled(type >= 0);
		easeOut_->setEnabled(type >= 0);
		reverse_->setEnabled(type >= 0);
		softness_->setEnabled(type >= 0 && Transitions::hasSoftEdge(TransitionType(type)));
	};
	connect(transition_, &QComboBox::currentIndexChanged, this, sync);
	sync();
}

void ProjectPresetDialog::buildTimelineTab(QFormLayout *form)
{
	timelineSummary_ = new QLabel(this);
	timelineSummary_->setWordWrap(true);
	timelineSummary_->setToolTip(QStringLiteral("Set up tracks, tags, and sound rules in the editor to save them here."));
	form->addRow(QStringLiteral("Saved setup"), timelineSummary_);
	auto *sounds = new QComboBox(this);
	sounds->addItem(QStringLiteral("Choose saved tags and sounds…"));
	sounds->addItems(SoundPresets::names());
	form->addRow(QStringLiteral("Tags and sound rules"), sounds);
	connect(sounds, &QComboBox::activated, this, [this, sounds](int i) {
		if (i > 0) {
			const QJsonObject saved = SoundPresets::load(sounds->itemText(i));
			if (!saved.isEmpty()) {
				draft_.tagsAndSounds = saved;
				refreshTimelineSummary();
			}
			sounds->setCurrentIndex(0);
		}
	});
	originalVolume_ = new QSpinBox(this);
	originalVolume_->setRange(0, 150);
	originalVolume_->setSuffix(QStringLiteral("%"));
	form->addRow(QStringLiteral("Original audio"), originalVolume_);
	duckOriginal_ = new QCheckBox(QStringLiteral("Duck original audio under narration"), this);
	form->addRow(QString(), duckOriginal_);
}

void ProjectPresetDialog::refreshTimelineSummary()
{
	timelineSummary_->setText(QStringLiteral("%1 tracks, %2 tags, %3 sound rules")
					 .arg(draft_.tracks.size())
					 .arg(draft_.tagsAndSounds.value(QStringLiteral("tags")).toArray().size())
					 .arg(draft_.tagsAndSounds.value(QStringLiteral("rules")).toArray().size()));
}

void ProjectPresetDialog::loadPreset(const ProjectPreset &preset)
{
	draft_ = preset;
	orientation_->setCurrentIndex(preset.canvas.height() > preset.canvas.width() ? 1 : 0);
	longEdge_->setValue(std::max(preset.canvas.width(), preset.canvas.height()));
	shortEdge_->setValue(std::min(preset.canvas.width(), preset.canvas.height()));
	fps_->setValue(preset.fps);
	background_->setText(preset.background.name(QColor::HexRgb));
	const auto loadStyle = [](const StyleControls &controls, const std::optional<TlText> &style) {
		const QSignalBlocker block(controls.styles);
		controls.styles->setItemData(1, style ? QVariant(textStyleToJson(*style)) : QVariant());
		if (auto *model = qobject_cast<QStandardItemModel *>(controls.styles->model()))
			model->item(1)->setEnabled(style.has_value());
		controls.styles->setCurrentIndex(style ? 1 : 0);
		controls.size->setValue(style ? style->fontPx : 0);
	};
	loadStyle(text_, preset.defaults.textStyle);
	loadStyle(subtitles_, preset.defaults.subtitleStyle);
	const auto transition = preset.defaults.transition.value_or(TlTransition{});
	transition_->setCurrentIndex(preset.defaults.transition ? int(transition.type) + 1 : 0);
	easeIn_->setCurrentIndex(int(transition.easeIn));
	easeOut_->setCurrentIndex(int(transition.easeOut));
	softness_->setValue(transition.softness);
	reverse_->setChecked(transition.reverse);
	transitionMs_->setValue(preset.defaults.transitionMs);
	originalVolume_->setValue(preset.originalVolume);
	duckOriginal_->setChecked(preset.duckOriginal);
	refreshTimelineSummary();
}

ProjectPreset ProjectPresetDialog::preset() const
{
	ProjectPreset out = draft_;
	const int shortSide = std::min(shortEdge_->value(), longEdge_->value()) & ~1;
	const int longSide = std::max(shortEdge_->value(), longEdge_->value()) & ~1;
	out.canvas = orientation_->currentIndex() == 0 ? QSize(longSide, shortSide) : QSize(shortSide, longSide);
	out.fps = fps_->value() >= 1.0 ? fps_->value() : 0.0;
	const auto style = [](const StyleControls &controls) -> std::optional<TlText> {
		const QJsonObject json = controls.styles->currentData().toJsonObject();
		if (json.isEmpty() && controls.size->value() == 0)
			return std::nullopt;
		TlText value;
		if (!json.isEmpty())
			applyTextStyleFromJson(json, value);
		if (controls.size->value() > 0)
			value.fontPx = std::max(6, controls.size->value());
		return value;
	};
	out.defaults.textStyle = style(text_);
	out.defaults.subtitleStyle = style(subtitles_);
	const int type = transition_->currentData().toInt();
	if (type >= 0) {
		TlTransition transition;
		transition.type = TransitionType(type);
		transition.easeIn = tlEaseFromInt(easeIn_->currentIndex());
		transition.easeOut = tlEaseFromInt(easeOut_->currentIndex());
		transition.softness = softness_->value();
		transition.reverse = reverse_->isChecked();
		out.defaults.transition = transition;
	} else {
		out.defaults.transition.reset();
	}
	out.defaults.transitionMs = transitionMs_->value();
	out.originalVolume = originalVolume_->value();
	out.duckOriginal = duckOriginal_->isChecked();
	return out;
}

void ProjectPresetDialog::refreshChoices(const QString &name)
{
	QString error;
	presets_ = project_presets::load(&error);
	presetList_->clear();
	presetList_->addItem(QStringLiteral("Current project settings"));
	for (auto it = presets_.constBegin(); it != presets_.constEnd(); ++it)
		presetList_->addItem(it.key(), it.key());
	presetList_->setCurrentIndex(std::max(0, presetList_->findData(name)));
	if (!error.isEmpty())
		QMessageBox::warning(this, QStringLiteral("Project presets"), error);
}

void ProjectPresetDialog::savePreset()
{
	bool accepted = false;
	const QString name = QInputDialog::getText(this, QStringLiteral("Save project preset"), QStringLiteral("Name"),
						   QLineEdit::Normal, presetList_->currentData().toString(), &accepted)
				     .trimmed();
	if (!accepted || name.isEmpty())
		return;
	const bool replace = presets_.contains(name);
	if (replace && QMessageBox::question(this, QStringLiteral("Replace project preset"),
					      QStringLiteral("Replace the preset “%1”?").arg(name)) != QMessageBox::Yes)
		return;
	const ProjectPreset current = preset();
	QString error;
	if (!project_presets::save(name, current, replace, error)) {
		QMessageBox::warning(this, QStringLiteral("Save project preset"), error);
		return;
	}
	refreshChoices(name);
	loadPreset(current);
}

} // namespace harpia
