// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <functional>
#include <QAbstractButton>
#include <QColor>
#include <QHash>
#include <QList>
#include <QSet>
#include <QStringList>
#include <QWidget>
#include "common/settings_enums.h"

class QComboBox;
class QGroupBox;
class QHBoxLayout;
class QLabel;
class QLayout;
class QLineEdit;
class QScrollArea;
class QSlider;
class QVBoxLayout;

namespace Settings {
class BasicSetting;
}

namespace VkDeviceInfo {
class Record;
}

namespace ConfigurationShared {
class Widget;
}

namespace Spotlight {

class BigPictureCueBar;
struct ControllerCue;

namespace SettingsColor {
QColor Green();
QColor Gold();
QColor Blue();
QColor Lavender();
} // namespace SettingsColor

struct PerformancePreset {
    Settings::ResolutionSetup resolution;
    Settings::ScalingFilter filter;
    Settings::AntiAliasing anti_aliasing;
    bool frame_generation;

    bool operator==(const PerformancePreset&) const = default;
};

inline constexpr std::array PerformancePresets{
    PerformancePreset{Settings::ResolutionSetup::Res3_4X, Settings::ScalingFilter::Bilinear,
                      Settings::AntiAliasing::None, false},
    PerformancePreset{Settings::ResolutionSetup::Res1X, Settings::ScalingFilter::Fsr3,
                      Settings::AntiAliasing::Fxaa, false},
    PerformancePreset{Settings::ResolutionSetup::Res2X, Settings::ScalingFilter::Fsr,
                      Settings::AntiAliasing::Smaa, false},
};

int PerformancePresetIndex(const PerformancePreset& values);
/// The preset tier Auto picks for a GPU: 0 low-end, 1 mid-range, 2 high-end.
int SuggestedPresetTier(const QString& gpu_name, bool fsr4_capable);
/// The preset Auto picks for a GPU: 0 Low, 1 Mid, 2 High. Without a GPU it is Low.
int SuggestedPresetTier(const VkDeviceInfo::Record* device);
QString PerformancePresetName(int index);

/// A performance preset choice of Settings > General: Auto, Low-end, Mid-range or High-end.
class PresetCard final : public QAbstractButton {
public:
    PresetCard(const QString& title, QString description, QWidget* parent = nullptr);
    void SetSuggestion(QString device, QString tier);
    /// A card for another page that shows this card's state and clicks it.
    PresetCard* Mirror(QWidget* parent);

protected:
    void paintEvent(QPaintEvent*) override;

private:
    QString description;
    QString suggestion;
    QString suggested_tier;
};

class ToggleSwitch;

/// One section of a category's Advanced view. Each item is a setting key or a source widget's
/// object name; a leading '>' nests the row under the one before it, and "key|Title|Description"
/// replaces the row's wording.
struct AdvancedSection {
    QString title;
    QString hint;
    QStringList items;
    /// The tab this section belongs to; sections sharing a chip label show together.
    QString chip;
    /// Sits at the right of the section's title, such as an "Add folder" button.
    QWidget* action = nullptr;
};

/// A rounded message line with an icon, tinted by its tone. An empty message hides it.
class StatusBanner final : public QWidget {
public:
    enum class Tone { Info, Success, Warning, Error };
    StatusBanner();
    void Set(const QString& message, Tone tone);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    QColor Ink() const;

    QLabel* icon;
    QLabel* text;
    Tone tone = Tone::Info;
};

class SettingsPage final : public QWidget {
    Q_OBJECT

public:
    explicit SettingsPage(QWidget* parent, bool per_game);

    int AddQuickCategory();
    void AddDivider();
    int AddCategory(const QString& title, const QString& subtitle, const QString& icon,
                    const QColor& color);
    /// A page without a sidebar entry, reached from a row of its parent category.
    /// A wide page hides the sidebar while it is shown.
    int AddSubPage(int parent, const QString& title, const QString& subtitle, bool wide = false);
    /// Builds the category's rows the first time it is shown or searched.
    void SetBuilder(int category, std::function<void()> build);
    /// `action` sits at the right of the section's title, such as an "Add folder" button.
    QVBoxLayout* AddSection(int category, const QString& title = {}, bool advanced = false,
                            QWidget* action = nullptr);
    /// Adds the category's hand-built Advanced rows the first time its Advanced view is built.
    void SetAdvancedBuilder(int category, std::function<void()> build);
    void AddBlock(int category, QWidget* widget, QString search_label, bool advanced = false);
    /// Shows an existing settings page as Spotlight rows, built when first needed. `make` creates
    /// or returns the page the first time its rows are needed. The page stays hidden and keeps its
    /// own load and apply logic; the rows edit its controls.
    void AddPage(int category, std::function<QWidget*()> make, const QString& name,
                 bool advanced = true);
    void AddPage(int category, QWidget* page, const QString& name, bool advanced = true);
    /// Lays the category's Advanced view out in these sections. Rows of its advanced pages that
    /// match no item and are not in `removed` collect under "More".
    void SetAdvancedSections(int category, QList<AdvancedSection> sections,
                             QStringList removed = {});
    /// Adds a hand-built row to the Advanced section that lists `key`.
    QLabel* AddAdvancedRow(int category, const QString& key, const QString& title,
                           const QString& description, QWidget* control);
    /// Adds a hand-built widget, such as a list or a card grid, to the section that lists `key`.
    bool AddAdvancedWidget(int category, const QString& key, QWidget* widget,
                           const QString& search_text);
    void AddAdvancedNote(int category, const QString& key, const QString& text,
                         const QAbstractButton* toggle = nullptr);
    QSize minimumSizeHint() const override;
    void SetCategory(int category);
    QWidget* CurrentPanel() const;
    /// Holds the rows of the open category, or of every category a search matches.
    QWidget* Rows() const;
    /// The category rail or the column beside it, whichever holds this control.
    QWidget* PaneOf(const QWidget* control) const;
    void SetCues(const QList<ControllerCue>& cues);
    bool NavigateBack();
    void SetTab(int category, const QString& tab);
    void SetSearchAliases(const QString& key, const QStringList& aliases);
    void SetProfileWidget(QWidget* widget);
    QAbstractButton* ResetButton() const {
        return reset_button;
    }
    QAbstractButton* ScopeButton() const {
        return scope_button;
    }
    void SetFooter(QWidget* widget);
    void SetGame(const QString& title, const QPixmap& icon);

    static QLabel* Text(const QString& text, int size, int weight = 500, bool secondary = false);
    /// A single-line label that elides to its available width instead of widening its layout,
    /// keeping the full text in text() and showing it in a tooltip when elided.
    static QLabel* ElidingText(const QString& text, int size, int weight = 500,
                               bool secondary = false,
                               Qt::TextElideMode mode = Qt::ElideRight);
    /// A transparent container that lays action controls out in a row and wraps them when narrow.
    static QWidget* ActionBar(const QList<QWidget*>& actions, int spacing = 8);
    /// A muted line with an info icon, as under a category's Everyday rows.
    static QWidget* Note(const QString& text);
    static QPixmap WholeIcon(const QPixmap& icon, int size, qreal dpr);
    static QPixmap WholeIcon(const QPixmap& icon, QSize size, qreal dpr);
    static QWidget* Badge(const QString& text, const QColor& fill, const QColor& ink);
    static QWidget* Card(const QString& icon = {}, int image_size = 0);
    static QLabel* AddRow(QVBoxLayout* group, const QString& title, const QString& description,
                          const QString& icon, const QColor& color, QWidget* control,
                          const QString& tooltip = {}, const QPixmap& image = {});
    static QAbstractButton* Manage(const QString& text = {});
    static QAbstractButton* SectionLink(const QString& title);
    /// Indents a row AddRow made under the one before it, with an elbow.
    static void NestRow(QLabel* detail);
    /// The row AddRow made around the detail label it returned.
    static QWidget* RowOf(QLabel* detail);
    static ConfigurationShared::Widget* Editor(QWidget* page,
                                               const Settings::BasicSetting& setting);
    static QWidget* BindSetting(ConfigurationShared::Widget* source);
    static QComboBox* BindCombo(QComboBox* source, const QString& placeholder = {},
                               std::function<QString(const QComboBox&, int)> closed_label = {},
                               std::function<void()> before_popup = {});
    static QString ClosedSettingLabel(const QComboBox* source, u32 setting_id, int index);
    static QWidget* BindToggle(QAbstractButton* source);
    static QWidget* BindToggle(QGroupBox* source);
    static QWidget* BindSpin(QWidget* source);
    static QWidget* BindSlider(QSlider* source);
    static QWidget* BindLineEdit(QLineEdit* source);
    static QAbstractButton* BindButton(QAbstractButton* source, const QString& text = {});
    static void WatchOverride(ConfigurationShared::Widget* source, QWidget* context,
                              std::function<void()> update);
    static void SetComboIndex(QComboBox* source, int index);
    /// Shows the inheritance state and a per-game reset. Refresh when `is_custom` may change.
    static QWidget* WithOverride(QWidget* control, std::function<bool()> is_custom,
                                 std::function<void()> reset, const QString& global_value = {});
    static void RefreshOverride(QWidget* combined);

signals:
    void BackRequested();

protected:
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    struct Block {
        QWidget* widget;
        QString search_label;
    };
    struct Page {
        std::function<QWidget*()> make;
        QWidget* source = nullptr;
        QString name;
        bool advanced;
    };
    struct Slot {
        int section = 0;
        int order = 0;
        bool nested = false;
        QString title;
        QString description;
        QString key;
    };
    struct Category {
        QString title;
        QString icon;
        QColor color;
        QAbstractButton* button = nullptr;
        QAbstractButton* phone_button = nullptr;
        QWidget* panel = nullptr;
        int parent = -1;
        bool wide = false;
        int basic_count = 0;
        QList<Block> blocks;
        QList<Page> pages;
        std::function<void()> build;
        std::function<void()> build_advanced;
        bool basic_built = false;
        bool advanced_built = false;
        QHash<QString, QWidget*> chip_groups;
        QString active_chip;
        QList<AdvancedSection> sections;
        QHash<QString, Slot> slot_map;
        QSet<QString> removed;
        QList<QWidget*> section_widgets;
        QList<QVBoxLayout*> section_rows;
        QWidget* chips = nullptr;
        QScrollArea* tab_scroll = nullptr;
        QWidget* sections_area = nullptr;
        int more_section = -1;
        int advanced_rows = 0;
    };

    void Build(int category, bool with_advanced);
    void BuildPage(int category, Page& page);
    static QWidget* Source(Page& page);
    void BuildSections(int category);
    QVBoxLayout* NewSection(int category, const QString& title, const QString& hint,
                            const QString& chip, QWidget* action = nullptr, bool advanced = true);
    QLabel* PlaceRow(int category, const Slot& slot, const QString& title,
                     const QString& description, const QString& tooltip, QWidget* control);
    QString SearchContext(const Category& entry, const QWidget* section) const;
    bool RefreshCategory(int category);
    void UpdateSearch();
    void SyncFrameEdges();
    void UpdateInsets();
    void UpdateBigPictureLayout();
    void PaintProfile();

    const bool per_game;
    QWidget* navigation;
    QScrollArea* rail_scroll;
    QWidget* phone_strip = nullptr;
    QScrollArea* phone_pill_scroll = nullptr;
    QHBoxLayout* phone_pills = nullptr;
    QAbstractButton* phone_back = nullptr;
    QHBoxLayout* phone_top = nullptr;
    QVBoxLayout* sidebar_header = nullptr;
    QLabel* settings_title = nullptr;
    QLabel* magnifier = nullptr;
    QAbstractButton* profile_button = nullptr;
    BigPictureCueBar* cue_bar = nullptr;
    QWidget* edges = nullptr;
    QWidget* watched_window = nullptr;
    QVBoxLayout* sidebar;
    QVBoxLayout* content;
    QHBoxLayout* header_row;
    QVBoxLayout* main_column;
    QScrollArea* scroll;
    QLineEdit* search;
    QWidget* search_shortcut;
    QWidget* parent_link;
    QLabel* parent_name;
    QLabel* heading;
    QWidget* empty;
    QAbstractButton* scope_button;
    QAbstractButton* reset_button;
    QHash<QString, QString> search_aliases;
    QList<Category> categories;
    int current_category = -1;
    int quick_category = -1;
    int unfiltered_category = -1;
    bool filtering = false;
    bool building = false;
};

} // namespace Spotlight
