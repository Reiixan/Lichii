// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <functional>
#include <iterator>
#include <QColorDialog>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QGraphicsItem>
#include <QHeaderView>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QScrollArea>
#include <QStandardItemModel>
#include <QTreeView>
#include <QtConcurrent/QtConcurrent>
#include <qnamespace.h>
#include <qtreeview.h>

#include "common/assert.h"
#include "common/fs/path_util.h"
#include "common/nextendo.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "configuration/system/new_user_dialog.h"
#include "core/constants.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "lichii/configuration/configure_profile_manager.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/util/limitable_input_dialog.h"
#include "ui_configure_profile_manager.h"

namespace {

QString GetImagePath(const Common::UUID& uuid) {
    const auto path =
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
        fmt::format("system/save/8000000000000010/su/avators/{}.jpg", uuid.FormattedString());
    return QString::fromStdString(Common::FS::PathToUTF8String(path));
}

QString GetAccountUsername(const Service::Account::ProfileManager& manager, Common::UUID uuid) {
    Service::Account::ProfileBase profile{};
    if (!manager.GetProfileBase(uuid, profile)) {
        return {};
    }

    const auto text = Common::StringFromFixedZeroTerminatedBuffer(
        reinterpret_cast<const char*>(profile.username.data()), profile.username.size());
    return QString::fromStdString(text);
}

QPixmap GetIcon(const Common::UUID& uuid) {
    QPixmap icon{GetImagePath(uuid)};

    if (!icon) {
        icon.fill(Qt::black);
        icon.loadFromData(Core::Constants::ACCOUNT_BACKUP_JPEG.data(),
                          static_cast<u32>(Core::Constants::ACCOUNT_BACKUP_JPEG.size()));
    }

    return icon.scaled(64, 64, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}

class ProfileButton final : public QAbstractButton {
public:
    explicit ProfileButton(bool rail_, int avatar_size_ = 0) : rail{rail_}, avatar_size{avatar_size_} {
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setFixedHeight(avatar_size ? qRound(avatar_size * 1.46) : rail ? 62 : 68);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setFont(Spotlight::Font(avatar_size ? qRound(avatar_size * 0.42) : 16, 600));
    }

    void SetProfile(const QStandardItem& item, bool current) {
        setText(item.text());
        setIcon(item.icon());
        setCheckable(!rail);
        setChecked(current);
        setAccessibleName(rail ? tr("Switch user: %1").arg(text()) : text());
    }

protected:
    void paintEvent(QPaintEvent*) override {
        namespace Color = Spotlight::Color;
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        painter.setBrush(isChecked()    ? Color::AccentSoft()
                         : underMouse() ? Color::RowHover()
                                        : Qt::transparent);
        painter.setPen(Spotlight::HasKeyboardFocus(this) ? QPen(Color::Accent(), 2) : Qt::NoPen);
        painter.drawRoundedRect(rect().adjusted(1, 1, -1, -1), 12, 12);
        const int size = avatar_size ? avatar_size : rail ? 42 : 48;
        const QRect avatar(rail ? 8 : 12, (height() - size) / 2, size, size);
        QPainterPath crop;
        crop.addEllipse(avatar);
        painter.setClipPath(crop);
        painter.drawPixmap(avatar, icon().pixmap(avatar.size(), devicePixelRatioF()));
        painter.setClipping(false);
        const int left = avatar.right() + 13;
        const int space = width() - left - 40;
        painter.setPen(Color::Text());
        const bool subtitle = avatar_size && isChecked();
        const int sub_height = subtitle ? qRound(size * 0.45) : 0;
        painter.drawText(QRect(left, rail ? 8 : 0, space, rail ? 24 : height() - sub_height),
                         Qt::AlignVCenter | Qt::AlignLeft,
                         fontMetrics().elidedText(text(), Qt::ElideRight, space));
        if (subtitle) {
            painter.setPen(Color::TextSoft());
            painter.setFont(Spotlight::Font(qRound(size * 0.34), 400));
            painter.drawText(QRect(left, height() / 2 + 2, space, sub_height),
                             Qt::AlignVCenter | Qt::AlignLeft, tr("Current profile"));
        }
        if (rail) {
            painter.setPen(Color::TextSoft());
            painter.setFont(Spotlight::Font(13, 400));
            painter.drawText(
                QRect(left, 32, space, 20), Qt::AlignVCenter | Qt::AlignLeft,
                painter.fontMetrics().elidedText(tr("Switch user"), Qt::ElideRight, space));
        }
        if (rail || isChecked()) {
            painter.drawPixmap(width() - 30, (height() - 18) / 2,
                               Spotlight::IconPixmap(rail ? u"caret-down" : u"check-circle-fill",
                                                     18, rail ? Color::TextSoft() : Color::Accent(),
                                                     devicePixelRatioF()));
        }
    }

private:
    const bool rail;
    const int avatar_size;
};

} // Anonymous namespace

ConfigureProfileManager::ConfigureProfileManager(Core::System& system_, QWidget* parent)
    : QWidget(parent), ui{std::make_unique<Ui::ConfigureProfileManager>()},
      profile_manager{system_.GetProfileManager()}, system{system_} {
    ui->setupUi(this);

    tree_view = new QTreeView;
    item_model = new QStandardItemModel(tree_view);
    item_model->insertColumns(0, 1);
    tree_view->setModel(item_model);
    tree_view->setAlternatingRowColors(true);
    tree_view->setSelectionMode(QHeaderView::SingleSelection);
    tree_view->setSelectionBehavior(QHeaderView::SelectRows);
    tree_view->setVerticalScrollMode(QHeaderView::ScrollPerPixel);
    tree_view->setHorizontalScrollMode(QHeaderView::ScrollPerPixel);
    tree_view->setEditTriggers(QHeaderView::NoEditTriggers);
    tree_view->setUniformRowHeights(true);
    tree_view->setIconSize({64, 64});
    tree_view->setContextMenuPolicy(Qt::CustomContextMenu);

    // We must register all custom types with the Qt Automoc system so that we are able to use it
    // with signals/slots. In this case, QList falls under the umbrells of custom types.
    qRegisterMetaType<QList<QStandardItem*>>("QList<QStandardItem*>");

    layout = new QVBoxLayout;
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(tree_view);

    ui->scrollArea->setLayout(layout);

    connect(tree_view, &QTreeView::customContextMenuRequested, this,
            &ConfigureProfileManager::showContextMenu);

    connect(tree_view, &QTreeView::clicked, this, &ConfigureProfileManager::SelectUser);

    connect(ui->pm_add, &QPushButton::clicked, this, &ConfigureProfileManager::AddUser);

    confirm_dialog = new ConfigureProfileManagerDeleteDialog(this);
    connect(confirm_dialog, &ConfigureProfileManagerDeleteDialog::deleteUser, this,
            &ConfigureProfileManager::DeleteUser);

    scene = new QGraphicsScene;
    ui->current_user_icon->setScene(scene);

    RetranslateUI();
    SetConfiguration();
}

ConfigureProfileManager::~ConfigureProfileManager() = default;

void ConfigureProfileManager::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigureProfileManager::RetranslateUI() {
    ui->retranslateUi(this);
    item_model->setHeaderData(0, Qt::Horizontal, tr("Users"));
}

void ConfigureProfileManager::SetConfiguration() {
    enabled = !system.IsPoweredOn();
    item_model->removeRows(0, item_model->rowCount());
    list_items.clear();

    PopulateUserList();
    UpdateCurrentUser();
}

void ConfigureProfileManager::PopulateUserList() {
    if (!system.IsPoweredOn()) {
        profile_manager.ResetUserSaveFile();
    }
    const auto& profiles = profile_manager.GetAllUsers();
    for (const auto& user : profiles) {
        Service::Account::ProfileBase profile{};
        if (!profile_manager.GetProfileBase(user, profile)) {
            continue;
        }

        const auto username = Common::StringFromFixedZeroTerminatedBuffer(
            reinterpret_cast<const char*>(profile.username.data()), profile.username.size());

        list_items.push_back(QList<QStandardItem*>{
            new QStandardItem{GetIcon(user), QString::fromStdString(username)}});
    }

    for (const auto& item : list_items)
        item_model->appendRow(item);
}

void ConfigureProfileManager::UpdateCurrentUser() {
    ui->pm_add->setEnabled(profile_manager.GetUserCount() < Service::Account::MAX_USERS);

    const auto& current_user = profile_manager.GetUser(Settings::values.current_user.GetValue());
    ASSERT(current_user);
    const auto username = GetAccountUsername(profile_manager, *current_user);

    scene->clear();
    scene->addPixmap(
        GetIcon(*current_user).scaled(64, 64, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    ui->current_user_username->setText(username);
}

void ConfigureProfileManager::ApplyConfiguration() {
    if (!enabled) {
        return;
    }
}

QWidget* ConfigureProfileManager::CreateSwitcher(std::function<void()> manage) {
    auto* button = new ProfileButton(true);
    const auto refresh = [this, button] {
        if (auto* item = item_model->item(Settings::values.current_user.GetValue())) {
            button->SetProfile(*item, false);
        }
    };
    connect(this, &ConfigureProfileManager::CurrentUserChanged, button, refresh);
    connect(item_model, &QAbstractItemModel::dataChanged, button, refresh);
    connect(item_model, &QAbstractItemModel::rowsRemoved, button, refresh);
    refresh();
    connect(button, &QAbstractButton::clicked, this, [this, button, manage = std::move(manage)] {
        using namespace Spotlight;
        const auto screen = button->screen()->geometry();
        const auto factor = FormFactorForSize(screen.size());
        const bool bp = factor != BigPictureFormFactor::Desktop;
        const bool phone = factor == BigPictureFormFactor::Phone;
        const bool tv = factor == BigPictureFormFactor::TV;
        const auto px = [tv, scale = BigPictureTvScale(screen.size())](int large, int small) {
            return tv ? qRound(large * scale) : small;
        };
        auto* popup = new QWidget(button, Qt::Popup | Qt::FramelessWindowHint);
        popup->setAttribute(Qt::WA_DeleteOnClose);
        popup->setAttribute(Qt::WA_TranslucentBackground);
        auto* outer = new QVBoxLayout(popup);
        outer->setContentsMargins(0, 0, 0, 0);
        auto* panel = new QWidget;
        panel->setObjectName(QStringLiteral("profilePopover"));
        panel->setStyleSheet(
            QStringLiteral("QWidget#profilePopover { background: %1; "
                           "border: 1px solid %2; border-radius: 18px; }")
                .arg(CssColor(Color::DialogSolid()), CssColor(Color::StrokeSubtle())));
        if (bp) {
            panel->setStyleSheet(
                QStringLiteral("QWidget#profilePopover { background: #15161E; "
                               "border: 1px solid rgba(255,255,255,46); border-radius: %1px; }")
                    .arg(px(33, phone ? 24 : 22)));
        }
        outer->addWidget(panel);
        auto* panel_layout = new QVBoxLayout(panel);
        panel_layout->setContentsMargins(22, 20, 22, 22);
        panel_layout->setSpacing(12);
        if (bp) {
            const int pad = px(48, phone ? 20 : 28);
            panel_layout->setContentsMargins(pad, phone ? 10 : pad, pad, phone ? 34 : pad);
            panel_layout->setSpacing(px(22, 14));
        }
        auto* heading = new QHBoxLayout;
        auto* title = SettingsPage::Text(tr("Switch user"), px(40, 24));
        title->setFont(DisplayFont(px(40, 24)));
        heading->addWidget(title, 1);
        auto* close = new CircleButton(QStringLiteral("x"), px(48, 32));
        close->setAccessibleName(tr("Close"));
        connect(close, &QAbstractButton::clicked, popup, &QWidget::close);
        heading->addWidget(close);
        panel_layout->addLayout(heading);
        auto* scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        auto* list = new QWidget;
        auto* users = new QVBoxLayout(list);
        users->setContentsMargins(0, 0, 0, 0);
        users->setSpacing(4);
        scroll->setWidget(list);
        scroll->viewport()->setAutoFillBackground(false);
        list->setAutoFillBackground(false);
        ProfileButton* selected{};
        for (int row = 0; row < item_model->rowCount(); ++row) {
            auto* entry = new ProfileButton(false, bp ? px(52, phone ? 40 : 36) : 0);
            entry->SetProfile(*item_model->item(row),
                              row == Settings::values.current_user.GetValue());
            if (entry->isChecked()) {
                selected = entry;
            }
            connect(entry, &QAbstractButton::clicked, this, [this, popup, row] {
                popup->close();
                SelectUserAt(row);
            });
            users->addWidget(entry);
        }
        const auto bounds = bp ? screen : button->screen()->availableGeometry();
        scroll->setFixedHeight(std::min(list->minimumSizeHint().height(),
                                        bounds.height() - px(340, 180)));
        panel_layout->addWidget(scroll);
        auto* actions = new QHBoxLayout;
        auto* add = new PillButton(tr("Add a profile"), QStringLiteral("plus"));
        add->setEnabled(CanAddUser());
        connect(add, &QAbstractButton::clicked, this, [this, popup] {
            popup->close();
            AddUser();
        });
        auto* profiles = SettingsPage::SectionLink(tr("Manage profiles"));
        if (bp) {
            add->SetButtonHeight(px(50, phone ? 38 : 34), px(21, 14));
            profiles->setFont(Font(px(20, 14), 600));
        }
        connect(profiles, &QAbstractButton::clicked, this, [popup, manage] {
            popup->close();
            manage();
        });
        actions->addWidget(add);
        actions->addStretch();
        actions->addWidget(profiles);
        panel_layout->addLayout(actions);
        if (bp) {
            popup->setFixedWidth(phone ? screen.width() : px(600, 380));
        } else {
            popup->setMinimumWidth(380);
        }
        popup->adjustSize();
        const QPoint anchor = button->mapToGlobal(QPoint(0, button->height()));
        if (bp) {
            popup->move(phone ? screen.left() : screen.right() + 1 - px(96, 48) - popup->width(),
                        screen.top() + (phone ? screen.height() - popup->height() : px(130, 84)));
        } else {
            popup->move(std::min(anchor.x(), bounds.right() - popup->width()),
                        std::max(bounds.top(), anchor.y() - popup->height()));
        }
        popup->show();
        if (bp && selected) {
            selected->setFocus(Qt::TabFocusReason);
            scroll->ensureWidgetVisible(selected);
        }
    });
    return button;
}

void ConfigureProfileManager::saveImage(QPixmap pixmap, Common::UUID uuid) {
    const auto image_path = GetImagePath(uuid);
    if (QFile::exists(image_path) && !QFile::remove(image_path)) {
        QMessageBox::warning(
            this, tr("Error deleting image"),
            tr("Error occurred attempting to overwrite previous image at: %1.").arg(image_path));
        return;
    }

    const auto raw_path = QString::fromStdString(Common::FS::PathToUTF8String(
        Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) / "system/save/8000000000000010"));
    const QFileInfo raw_info{raw_path};
    if (raw_info.exists() && !raw_info.isDir() && !QFile::remove(raw_path)) {
        QMessageBox::warning(this, tr("Error deleting file"),
                             tr("Unable to delete existing file: %1.").arg(raw_path));
        return;
    }

    const QString absolute_dst_path = QFileInfo{image_path}.absolutePath();
    if (!QDir{raw_path}.mkpath(absolute_dst_path)) {
        QMessageBox::warning(
            this, tr("Error creating user image directory"),
            tr("Unable to create directory %1 for storing user images.").arg(absolute_dst_path));
        return;
    }

    if (!pixmap.save(image_path, "JPEG", 100)) {
        QMessageBox::warning(this, tr("Error saving user image"),
                             tr("Unable to save image to file"));
        return;
    }
}

void ConfigureProfileManager::showContextMenu(const QPoint& pos) {
    const QModelIndex index = tree_view->indexAt(pos);
    if (!index.isValid())
        return;

    QMenu menu(this);

    QAction* edit = menu.addAction(tr("&Edit"));
    QAction* remove = menu.addAction(tr("&Delete"));

    QAction* chosen = menu.exec(tree_view->viewport()->mapToGlobal(pos));

    if (!chosen)
        return;

    if (chosen == edit) {
        EditUser();
    } else if (chosen == remove) {
        ConfirmDeleteUser();
    }
}

void ConfigureProfileManager::SelectUser(const QModelIndex& index) {
    Settings::values.current_user =
        std::clamp<s32>(index.row(), 0, static_cast<s32>(profile_manager.GetUserCount() - 1));

    UpdateCurrentUser();
    emit CurrentUserChanged();
}

bool ConfigureProfileManager::CanAddUser() const {
    return ui->pm_add->isEnabled();
}

void ConfigureProfileManager::SelectUserAt(int row) {
    tree_view->setCurrentIndex(item_model->index(row, 0));
    SelectUser(item_model->index(row, 0));
}

void ConfigureProfileManager::EditUserAt(int row) {
    tree_view->setCurrentIndex(item_model->index(row, 0));
    EditUser();
}

void ConfigureProfileManager::ConfirmDeleteUserAt(int row) {
    tree_view->setCurrentIndex(item_model->index(row, 0));
    ConfirmDeleteUser();
}

void ConfigureProfileManager::AddUser() {
    NewUserDialog* dialog = new NewUserDialog(this);

    connect(dialog, &NewUserDialog::userAdded, this, [dialog, this](User user) {
        auto uuid = user.uuid;
        auto username = user.username;
        auto pixmap = user.pixmap;

        profile_manager.CreateNewUser(uuid, username.toStdString());
        profile_manager.WriteUserSaveFile();
        item_model->appendRow(new QStandardItem{pixmap, username});

        saveImage(pixmap, uuid);
        UpdateCurrentUser();

        dialog->deleteLater();
    });

    connect(dialog, &QDialog::rejected, dialog, &QObject::deleteLater);

    dialog->ShowWithControllerFocus();
}

void ConfigureProfileManager::EditUser() {
    const auto user_data = tree_view->currentIndex();
    const auto user_idx = user_data.row();
    const auto uuid = profile_manager.GetUser(user_idx);
    ASSERT(uuid);

    Service::Account::ProfileBase profile{};
    if (!profile_manager.GetProfileBase(*uuid, profile))
        return;

    std::string username;
    username.reserve(32);

    std::ranges::copy_if(profile.username, std::back_inserter(username),
                         [](u8 byte) { return byte != 0; });

    NewUserDialog* dialog = new NewUserDialog(uuid.value(), username, tr("Edit profile"), this);
    connect(dialog, &NewUserDialog::deleteRequested, this, &ConfigureProfileManager::ConfirmDeleteUser);

    connect(dialog, &NewUserDialog::userAdded, this,
            [dialog, profile, user_idx, uuid, this](User user) mutable {
                // TODO: MOVE UUID
                // auto new_uuid = user.uuid;
                auto new_username = user.username;
                auto pixmap = user.pixmap;

                auto const uuid_val = uuid.value();

                const auto username_std = new_username.toStdString();
                std::fill(profile.username.begin(), profile.username.end(), '\0');
                std::copy(username_std.begin(), username_std.end(), profile.username.begin());

                profile_manager.SetProfileBase(uuid_val, profile);
                profile_manager.WriteUserSaveFile();

                item_model->setItem(user_idx, 0, new QStandardItem{pixmap, new_username});

                saveImage(pixmap, uuid_val);
                UpdateCurrentUser();

                dialog->deleteLater();
            });

    connect(dialog, &QDialog::rejected, dialog, &QObject::deleteLater);

    dialog->ShowWithControllerFocus();
}

void ConfigureProfileManager::ConfirmDeleteUser() {
    const auto index = tree_view->currentIndex().row();
    const auto uuid = profile_manager.GetUser(index);
    ASSERT(uuid);
    const auto username = GetAccountUsername(profile_manager, *uuid);

    confirm_dialog->SetInfo(username, index);
    confirm_dialog->ShowWithControllerFocus();
}

void ConfigureProfileManager::DeleteUser(const int index) {
    const int current = Settings::values.current_user.GetValue();
    if (!profile_manager.RemoveProfileAtIndex(index)) {
        return;
    }

    Settings::values.current_user = current == index ? 0 : current - (current > index);
    profile_manager.WriteUserSaveFile();
    profile_manager.ResetUserSaveFile();

    UpdateCurrentUser();

    item_model->removeRows(index, 1);
    tree_view->clearSelection();
}

ConfigureProfileManagerDeleteDialog::ConfigureProfileManagerDeleteDialog(QWidget* parent)
    : Spotlight::Dialog{parent} {
    SetIcon(QStringLiteral("warning-circle"), Spotlight::Color::Destructive());
    SetSubtitle(tr("Every game save of this profile is deleted from this PC. This cannot be undone."));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel, this);
    auto* delete_button = buttons->addButton(tr("Delete profile"), QDialogButtonBox::AcceptRole);
    delete_button->setDefault(true);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSizeConstraint(QLayout::SetFixedSize);
    layout->addWidget(buttons);
    buttons->setMinimumWidth(370);

    connect(buttons, &QDialogButtonBox::rejected, this, [this]() { close(); });
    connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
        close();
        emit deleteUser(m_index);
    });
}

ConfigureProfileManagerDeleteDialog::~ConfigureProfileManagerDeleteDialog() = default;

void ConfigureProfileManagerDeleteDialog::SetInfo(const QString& username, int index) {
    if (Spotlight::IsBigPictureActive()) {
        auto* cancel = findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel);
        cancel->setDefault(true);
        cancel->setFocus();
    }
    setWindowTitle(tr("Delete %1?").arg(username));
    m_index = index;
}
