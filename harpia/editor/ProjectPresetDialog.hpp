#pragma once

#include "ProjectPresets.hpp"

#include <QDialog>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QSpinBox;

namespace harpia {

class ProjectPresetDialog : public QDialog {
public:
	explicit ProjectPresetDialog(const ProjectPreset &initial, const QMap<QString, TlText> &styles,
				     bool creatingProject, QWidget *parent = nullptr);
	ProjectPreset preset() const;

private:
	struct StyleControls {
		QComboBox *styles = nullptr;
		QSpinBox *size = nullptr;
	};

	void buildFormatTab(QFormLayout *form);
	void buildTextTab(QFormLayout *form, const QMap<QString, TlText> &styles);
	void buildTransitionTab(QFormLayout *form);
	void buildTimelineTab(QFormLayout *form);
	void loadPreset(const ProjectPreset &preset);
	void refreshChoices(const QString &name = {});
	void savePreset();
	void refreshTimelineSummary();

	ProjectPreset initial_;
	ProjectPreset draft_;
	QMap<QString, ProjectPreset> presets_;
	QComboBox *presetList_ = nullptr;
	QComboBox *orientation_ = nullptr;
	QSpinBox *longEdge_ = nullptr;
	QSpinBox *shortEdge_ = nullptr;
	QDoubleSpinBox *fps_ = nullptr;
	QPushButton *background_ = nullptr;
	StyleControls text_;
	StyleControls subtitles_;
	QComboBox *transition_ = nullptr;
	QComboBox *easeIn_ = nullptr;
	QComboBox *easeOut_ = nullptr;
	QDoubleSpinBox *softness_ = nullptr;
	QSpinBox *transitionMs_ = nullptr;
	QCheckBox *reverse_ = nullptr;
	QLabel *timelineSummary_ = nullptr;
	QSpinBox *originalVolume_ = nullptr;
	QCheckBox *duckOriginal_ = nullptr;
};

} // namespace harpia
