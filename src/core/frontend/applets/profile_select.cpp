// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/frontend/applets/profile_select.h"
#include "core/hle/service/acc/profile_manager.h"

namespace Core::Frontend {

ProfileSelectApplet::~ProfileSelectApplet() = default;

DefaultProfileSelectApplet::DefaultProfileSelectApplet(
    Service::Account::ProfileManager& profile_manager_)
    : profile_manager{profile_manager_} {}

void DefaultProfileSelectApplet::Close() const {}

void DefaultProfileSelectApplet::SelectProfile(SelectProfileCallback callback,
                                               const ProfileSelectParameters& parameters) const {
    callback(profile_manager.GetCurrentUser().value_or(Common::UUID{}));
    LOG_INFO(Service_ACC, "called, selecting current user instead of prompting...");
}

} // namespace Core::Frontend
