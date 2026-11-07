/*
* Copyright (c) 2017, The Linux Foundation. All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are
* met:
*     * Redistributions of source code must retain the above copyright
*       notice, this list of conditions and the following disclaimer.
*     * Redistributions in binary form must reproduce the above
*       copyright notice, this list of conditions and the following
*       disclaimer in the documentation and/or other materials provided
*       with the distribution.
*     * Neither the name of The Linux Foundation nor the names of its
*       contributors may be used to endorse or promote products derived
*       from this software without specific prior written permission.
*
* THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED
* WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT
* ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS
* BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
* CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
* SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
* BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
* WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE
* OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
* IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/*
* Changes from Qualcomm Innovation Center are provided under the following license:
*
* Copyright (c) 2023 Qualcomm Innovation Center, Inc. All rights reserved.
* SPDX-License-Identifier: BSD-3-Clause-Clear
*/

#include <utils/utils.h>
#include <private/hw_info_interface.h>
#include <display_properties.h>
#include <utils/debug.h>
#include <vector>
#include <mutex>
#include <utils/multi_core_instantiator.h>

#ifndef TARGET_HEADLESS
#include "hw_info_drm.h"
#endif

#define __CLASS__ "HWInfoInterface"

namespace sdm {

int32_t HWInfoInterface::ref_count_ = 0;
sdm::MultiCoreInstance<uint32_t, HWInfoInterface *> HWInfoInterface::intf_;

namespace {
constexpr uint32_t kDemuraRoleCount = 5;
std::mutex demura_role_mutex;
std::map<uint32_t, uint32_t> demura_display_roles;
uint32_t next_demura_role = 1;

std::vector<uint32_t> GetDemuraDisplayAliases(uint32_t display_id) {
  std::vector<uint32_t> aliases = {display_id};
  // DisplayId encodes up to two DPU-local connectors for one physical display.
  for (uint32_t core_id = 0; core_id < 2; ++core_id) {
    if (DisplayId::GetCoreIdMap(display_id) & (1U << core_id)) {
      aliases.push_back(DisplayId(core_id, DisplayId::GetConnId(display_id, core_id)).GetDisplayId());
    }
  }
  return aliases;
}
}  // namespace

void HWInfoInterface::UpdateDemuraDisplayRoles(const HWDisplaysInfo &hw_displays_info) {
  std::lock_guard<std::mutex> lock(demura_role_mutex);
  for (const auto &entry : hw_displays_info) {
    const auto &info = entry.second;
    if (info.display_id < 0 || (info.display_type != kBuiltIn && info.display_type != kPluggable) ||
        (!info.is_primary && !info.is_connected)) {
      continue;
    }

    const auto aliases = GetDemuraDisplayAliases(static_cast<uint32_t>(info.display_id));
    uint32_t role = kDemuraRoleCount;
    bool found = false;
    bool ambiguous = false;
    for (uint32_t alias : aliases) {
      auto it = demura_display_roles.find(alias);
      if (it != demura_display_roles.end()) {
        ambiguous |= found && role != it->second;
        role = it->second;
        found = true;
      }
    }
    if (ambiguous) {
      role = kDemuraRoleCount;
    } else if (info.is_primary) {
      role = 0;
    } else if (!found) {
      role = next_demura_role;
      if (next_demura_role < kDemuraRoleCount) {
        ++next_demura_role;
      }
    }
    // Allocate roles in Android's connected physical-display enumeration order.
    // Keep assignments until final HWInfo teardown so hotplug cannot move a live calibration.
    for (uint32_t alias : aliases) {
      demura_display_roles[alias] = role;
    }
  }
}

uint64_t HWInfoInterface::GetDemuraPanelIdOverride(uint32_t display_id, bool is_primary) {
  return GetDemuraDisplayConfig(display_id, is_primary).panel_id_override;
}

DemuraDisplayConfig HWInfoInterface::GetDemuraDisplayConfig(uint32_t display_id,
                                                          bool is_primary) {
  auto get_override = [](const char *low_property, const char *high_property) {
    int low = 0, high = 0;
    Debug::GetProperty(low_property, &low);
    Debug::GetProperty(high_property, &high);
    return static_cast<uint64_t>(static_cast<uint32_t>(low)) |
           (static_cast<uint64_t>(static_cast<uint32_t>(high)) << 32);
  };

  if (is_primary) {
    DemuraDisplayConfig config;
    config.panel_id_override =
        get_override(DEMURA_PRIMARY_PANEL_OVERRIDE_LOW, DEMURA_PRIMARY_PANEL_OVERRIDE_HIGH);
    Debug::GetProperty(DISABLE_DEMURA_PRIMARY, &config.disable_demura);
    Debug::GetProperty(DISABLE_SPR_PRIMARY, &config.disable_spr);
    return config;
  }

  struct RoleProperties {
    const char *low;
    const char *high;
    const char *disable_demura;
    const char *disable_spr;
  };
  const RoleProperties roles[] = {
      {DEMURA_SECONDARY_PANEL_OVERRIDE_LOW,
       DEMURA_SECONDARY_PANEL_OVERRIDE_HIGH, DISABLE_DEMURA_SECONDARY, DISABLE_SPR_SECONDARY},
      {DEMURA_TERTIARY_PANEL_OVERRIDE_LOW,
       DEMURA_TERTIARY_PANEL_OVERRIDE_HIGH, DISABLE_DEMURA_TERTIARY, DISABLE_SPR_TERTIARY},
      {DEMURA_QUATERNARY_PANEL_OVERRIDE_LOW,
       DEMURA_QUATERNARY_PANEL_OVERRIDE_HIGH, DISABLE_DEMURA_QUATERNARY, DISABLE_SPR_QUATERNARY},
      {DEMURA_QUINARY_PANEL_OVERRIDE_LOW,
       DEMURA_QUINARY_PANEL_OVERRIDE_HIGH, DISABLE_DEMURA_QUINARY, DISABLE_SPR_QUINARY},
  };

  uint32_t role_index = kDemuraRoleCount;
  {
    std::lock_guard<std::mutex> lock(demura_role_mutex);
    auto role = demura_display_roles.find(display_id);
    if (role != demura_display_roles.end()) {
      role_index = role->second;
    }
  }
  if (role_index == 0 || role_index >= kDemuraRoleCount) {
    DemuraDisplayConfig config;
    config.disable_demura = 1;
    config.disable_spr = 1;
    return config;
  }

  const auto &role = roles[role_index - 1];
  DemuraDisplayConfig config;
  config.panel_id_override = get_override(role.low, role.high);
  Debug::GetProperty(role.disable_demura, &config.disable_demura);
  Debug::GetProperty(role.disable_spr, &config.disable_spr);
  return config;
}

DisplayError HWInfoInterface::Create(sdm::MultiCoreInstance<uint32_t, HWInfoInterface *> *intfs,
                                     std::bitset<8> core_ids) {
  DisplayError error = kErrorNone;
  for (uint32_t i = 0; i < core_ids.size(); i++) {
    if (!core_ids.test(i)) {
      continue;
    }

#ifndef TARGET_HEADLESS
    if (ref_count_ > 0 && intf_[i]) {
      intfs->At(i) = intf_[i];
      continue;
    }
#endif

    HWInfoInterface *hw_info = new HWInfoDRM(i);
    if (!hw_info) {
      DLOGE("Failed allocating HWInfoDRM(%d)", i);
      return kErrorCriticalResource;
    }

    error = hw_info->Init();

    if (error != kErrorNone) {
      delete hw_info;
      hw_info = NULL;
      if (i > 0) {
        ref_count_++;
      }
      return intfs->Size() ? kErrorNone : error;
    }

#ifndef TARGET_HEADLESS
    intfs->At(i) = hw_info;
    intf_[i] = hw_info;
#else
    *intfs[i] = nullptr;
#endif
  }
  ref_count_++;
  return error;
}

DisplayError HWInfoInterface::Destroy(sdm::MultiCoreInstance<uint32_t, HWInfoInterface *> &intfs) {
  ref_count_ = ref_count_ - 1 >= 0 ? --ref_count_ : 0;
  DLOGV("refcount: %d", ref_count_);
  if (!ref_count_) {
    {
      std::lock_guard<std::mutex> lock(demura_role_mutex);
      demura_display_roles.clear();
      next_demura_role = 1;
    }
    for (auto hw_info = intfs.Begin(); hw_info != intfs.End(); hw_info++) {
      delete hw_info->second;
    }
  }
  intf_.Clear();
  return kErrorNone;
}

}  // namespace sdm
