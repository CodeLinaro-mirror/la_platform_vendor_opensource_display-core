/*
* Copyright (c) 2014 - 2016, 2018, 2020-2021 The Linux Foundation. All rights reserved.
*
* Redistribution and use in source and binary forms, with or without modification, are permitted
* provided that the following conditions are met:
*    * Redistributions of source code must retain the above copyright notice, this list of
*      conditions and the following disclaimer.
*    * Redistributions in binary form must reproduce the above copyright notice, this list of
*      conditions and the following disclaimer in the documentation and/or other materials provided
*      with the distribution.
*    * Neither the name of The Linux Foundation nor the names of its contributors may be used to
*      endorse or promote products derived from this software without specific prior written
*      permission.
*
* THIS SOFTWARE IS PROVIDED "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
* LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
* NON-INFRINGEMENT ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
* BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
* OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
* STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

/*
 * ​Changes from Qualcomm Innovation Center, Inc. are provided under the following license:
 *
 * Copyright (c) 2023-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#include <dlfcn.h>
#include <signal.h>
#include <malloc.h>
#include <utils/constants.h>
#include <utils/debug.h>
#include <utils/locker.h>
#include <utils/utils.h>
#include <sys/mman.h>
#include <algorithm>
#include <private/hw_info_interface.h>
#include <map>
#include <vector>
#include <thread>
#include <utility>

#include "color_manager.h"
#include "core_impl.h"
#include "display_builtin.h"
#include "display_pluggable.h"
#include "display_virtual.h"
#include "display_null.h"
#include "hw_info_default.h"

#define __CLASS__ "CoreImpl"

#ifdef PROFILE_COVERAGE_DATA
extern "C" {

int __llvm_profile_runtime = 0;

void __llvm_profile_try_write_file(void);

}
#endif

namespace sdm {

CoreImpl::CoreImpl(BufferAllocator *buffer_allocator,
                   SocketHandler *socket_handler, std::shared_ptr<IPCIntf> ipc_intf,
                   std::bitset<8> core_ids)
  : buffer_allocator_(buffer_allocator), socket_handler_(socket_handler), ipc_intf_(ipc_intf),
    core_ids_(core_ids) {
  demura_parser_context_ = std::make_shared<DemuraParserManagerContext>();
}

DisplayError CoreImpl::Init() {
  SCOPE_LOCK(locker_);
  DisplayError error = kErrorNone;

  // Try to load extension library & get handle to its interface.
  if (extension_lib_.Open(EXTENSION_LIBRARY_NAME)) {
    if (!extension_lib_.Sym(CREATE_EXTENSION_INTERFACE_NAME,
                            reinterpret_cast<void **>(&create_extension_intf_)) ||
        !extension_lib_.Sym(DESTROY_EXTENSION_INTERFACE_NAME,
                            reinterpret_cast<void **>(&destroy_extension_intf_))) {
      DLOGE("Unable to load symbols, error = %s", extension_lib_.Error());
      return kErrorUndefined;
    }

    error = create_extension_intf_(EXTENSION_VERSION_TAG, &extension_intf_);
    if (error != kErrorNone) {
      DLOGE("Unable to create interface");
      return error;
    }
  } else {
#ifdef TRUSTED_VM
    // Any library linked to libsdmextension is not present for LE, LE wont be able to load the
    // libsdmextension library due to undefined reference. To avoid it mark it as fatal on LE
    DLOGE("Unable to load = %s, error = %s", EXTENSION_LIBRARY_NAME, extension_lib_.Error());
#else
    DLOGW("Unable to load = %s, error = %s", EXTENSION_LIBRARY_NAME, extension_lib_.Error());
#endif
  }

  int value = 0;
  Debug::Get()->GetProperty(ENABLE_NULL_DISPLAY_PROP, &value);
  enable_null_display_ = (value == 1);
  DLOGI("property: enable_null_display_ = %d", enable_null_display_);
  if (enable_null_display_) {
    hw_info_intf_[0] = new HWInfoDefault();
    return kErrorNone;
  }

  error = HWInfoInterface::Create(&hw_info_intf_, core_ids_);
  if (error != kErrorNone) {
    DisplayError err = HandleNullDisplay();
    if ((err != kErrorNone) || !enable_null_display_) {
      goto CleanupOnError;
    }
    hw_info_intf_[0] = new HWInfoDefault();
    return kErrorNone;
  }

  for (auto hw_info = hw_info_intf_.Begin(); hw_info != hw_info_intf_.End(); hw_info++) {
    HWResourceInfo hw_resource;
    error = hw_info->second->GetHWResourceInfo(&hw_resource);
    if (error != kErrorNone)
      goto CleanupOnError;
    hw_resource_.push_back(hw_resource);
  }

  InitializeSDMUtils();

  error = comp_mgr_.Init(hw_resource_, extension_intf_, buffer_allocator_, socket_handler_);

  if (error != kErrorNone) {
    goto CleanupOnError;
  }

  enable_null_display_ = !comp_mgr_.IsDisplayHWAvailable();
  if (enable_null_display_) {
    if (hw_info_intf_[0]) {
      HWInfoInterface::Destroy(hw_info_intf_);
    }
    hw_info_intf_[0] = new HWInfoDefault();
    return kErrorNone;
  }

  error = ColorManagerProxy::Init();
  // if failed, doesn't affect display core functionalities.
  if (error != kErrorNone) {
    DLOGW("Unable creating color manager and continue without it.");
  }

  // Populate hw_displays_info_ once.
  GetDisplaysStatus(&hw_displays_info_);

  // To-Do: Find primary card id, needed by GetFirstDisplayOnterfaceType

  // Must only call after GetDisplaysStatus
  if (ReserveDemuraPipeResources() != kErrorNone) {
    comp_mgr_.SetDemuraStatus(false);
  }
#ifndef TRUSTED_VM
  vm_cb_intf_ = new CoreIPCVmCallbackImpl(ipc_intf_, hw_info_intf_[0]);
  if (vm_cb_intf_) {
    vm_cb_intf_->Init();
  }
#endif
  signal(SIGPIPE, SIG_IGN);
  return kErrorNone;

CleanupOnError:
  HWInfoInterface::Destroy(hw_info_intf_);
  hw_info_intf_.Clear();
  hw_resource_.clear();

  return error;
}

void CoreImpl::ReleaseDemuraResources() {
  GenericPayload dummy;
  // A display can create the shared manager when no panel was eligible during
  // the initial resource scan. Look through the context as well as the Core
  // member so that manager-owned parsers are released in both cases.
  std::shared_ptr<DemuraParserManagerIntf> parser_manager = pm_intf_;
  if (!parser_manager && demura_parser_context_) {
    parser_manager = demura_parser_context_->GetParserManager();
  }
  if (parser_manager) {
    int ret = parser_manager->SetParameter(kDemuraParserManagerParamReleaseParsers, dummy);
    if (ret < 0) {
      DLOGW("Failed to release demura parsers");
    }
  }

  for (auto &it : demura_display_ids_)
    comp_mgr_.FreeDemuraFetchResources(it);
  demura_display_ids_.clear();
}

DisplayError CoreImpl::RequestVirtualDisplayId(int32_t *vdisp_id) {
  return comp_mgr_.RequestVirtualDisplayId(vdisp_id);
}

DisplayError CoreImpl::Deinit() {
  SCOPE_LOCK(locker_);
  if (vm_cb_intf_) {
    vm_cb_intf_->Deinit();
    delete vm_cb_intf_;
  }

  ReleaseDemuraResources();
  std::shared_ptr<DemuraParserManagerIntf> parser_manager = pm_intf_;
  if (!parser_manager && demura_parser_context_)
    parser_manager = demura_parser_context_->GetParserManager();
  if (parser_manager)
    parser_manager->Deinit();
  pm_intf_.reset();
  if (demura_parser_context_)
    demura_parser_context_->Reset();
  // Clear color manager, stc lib
  ColorManagerProxy::Deinit();

  comp_mgr_.Deinit();

  if (destroy_extension_intf_) {
    DisplayError error = destroy_extension_intf_(extension_intf_);
    if (error != kErrorNone) {
      DLOGE("Unable to destroy interface");
      return error;
    }
  }

  if (enable_null_display_) {
    for (auto info_intf = hw_info_intf_.Begin(); info_intf != hw_info_intf_.End(); info_intf++) {
      delete static_cast<HWInfoDefault *>(info_intf->second);
    }
  } else {
    HWInfoInterface::Destroy(hw_info_intf_);
  }
  hw_info_intf_.Clear();
#ifdef TRUSTED_VM
  // release free memory from the heap, needed for Trusted_VM due to the limited
  // carveout size
  malloc_trim(0);
#endif
  return kErrorNone;
}

DisplayError CoreImpl::CreateDisplay(SDMDisplayType type, DisplayEventHandler *event_handler,
                                     DisplayInterface **intf) {
  SCOPE_LOCK(locker_);

  if (!event_handler || !intf) {
    return kErrorParameters;
  }

  if (enable_null_display_) {
    return CreateNullDisplayLocked(intf);
  }

  DisplayBase *display_base = NULL;

  switch (type) {
    case kBuiltIn:
      display_base = new DisplayBuiltIn(event_handler, hw_info_intf_, buffer_allocator_,
                                        &comp_mgr_, ipc_intf_, demura_parser_context_);
      break;
    case kPluggable:
      display_base = new DisplayPluggable(event_handler, hw_info_intf_, buffer_allocator_,
                                          &comp_mgr_, ipc_intf_, demura_parser_context_);
      break;
    case kVirtual:
      display_base = new DisplayVirtual(event_handler, hw_info_intf_, buffer_allocator_,
                                        &comp_mgr_);
      break;
    default:
      DLOGE("Spurious display type %d", type);
      return kErrorParameters;
  }

  if (!display_base) {
    return kErrorMemory;
  }

  DisplayError error = display_base->Init();
  if (error != kErrorNone) {
    if (display_base->IsInitialized()) {
      DisplayError cleanup_error = display_base->Deinit();
      if (cleanup_error != kErrorNone) {
        DLOGW("Failed to clean up display after Init failure, error = %d", cleanup_error);
      }
    }
    delete display_base;
    return error;
  }

  *intf = display_base;
  return kErrorNone;
}

DisplayError CoreImpl::CreateDisplay(int32_t display_id, DisplayEventHandler *event_handler,
                                     DisplayInterface **intf) {
  SCOPE_LOCK(locker_);

  if (!event_handler || !intf) {
    return kErrorParameters;
  }

  if (enable_null_display_) {
    return CreateNullDisplayLocked(intf);
  }

  DisplayId disp_id = DisplayId(display_id);
  uint32_t core_count = (std::bitset<32> (disp_id.GetCoreIdMap())).count();

  // ToDo(devanshi): Fix when enabling virtual driver for dual core
  if (disp_id.GetDisplayId() != 0 && core_count == 0) {
    disp_id = DisplayId(0, display_id);
    core_count = 1;
  }

  auto iter = hw_displays_info_.find(disp_id.GetDisplayId());

  if (iter == hw_displays_info_.end()) {
    DLOGE("Spurious display id %d", display_id);
    return kErrorParameters;
  }

  DisplayBase *display_base = NULL;
  SDMDisplayType display_type = iter->second.display_type;

  if (core_count > hw_info_intf_.Size()) {
    return kErrorCriticalResource;
  }

  sdm::MultiCoreInstance<uint32_t, HWInfoInterface *> hw_info_intf;
  std::bitset<32> core_id_map = disp_id.GetCoreIdMap();
  for (auto info_intf = hw_info_intf_.Begin(); info_intf != hw_info_intf_.End(); info_intf++) {
    if (core_id_map[info_intf->first]) {
      hw_info_intf[info_intf->first] = (info_intf->second);
    }
  }

  switch (display_type) {
    case kBuiltIn:
      display_base = new DisplayBuiltIn(disp_id, event_handler, hw_info_intf,
                                        buffer_allocator_, &comp_mgr_, ipc_intf_,
                                        demura_parser_context_);
      break;
    case kPluggable:
      display_base = new DisplayPluggable(disp_id, event_handler, hw_info_intf,
                                          buffer_allocator_, &comp_mgr_, ipc_intf_,
                                          demura_parser_context_);
      break;
    case kVirtual:
      display_base = new DisplayVirtual(disp_id, event_handler, hw_info_intf,
                                        buffer_allocator_, &comp_mgr_);
      break;
    default:
      DLOGE("Spurious display type %d", display_type);
      return kErrorParameters;
  }

  if (!display_base) {
    return kErrorMemory;
  }

  DisplayError error = display_base->Init();
  if (error != kErrorNone) {
    if (display_base->IsInitialized()) {
      DisplayError cleanup_error = display_base->Deinit();
      if (cleanup_error != kErrorNone) {
        DLOGW("Failed to clean up display %d after Init failure, error = %d", display_id,
              cleanup_error);
      }
    }
    delete display_base;
    return error;
  }

  *intf = display_base;

  return kErrorNone;
}

DisplayError CoreImpl::CreateNullDisplay(DisplayInterface **intf) {
  SCOPE_LOCK(locker_);

  if (!intf) {
    return kErrorParameters;
  }

  return CreateNullDisplayLocked(intf);
}

DisplayError CoreImpl::CreateNullDisplayLocked(DisplayInterface **intf) {
  DisplayNull *display_null = new DisplayNull();

  if (!display_null) {
    return kErrorMemory;
  }

  DisplayError error = display_null->Init();
  if (error != kErrorNone) {
    delete display_null;
    return error;
  }

  *intf = display_null;

  return kErrorNone;
}

DisplayError CoreImpl::DestroyDisplay(DisplayInterface *intf) {
  SCOPE_LOCK(locker_);

  if (!intf) {
    return kErrorParameters;
  }

  if (enable_null_display_) {
    delete static_cast<DisplayNull *>(intf);
    return kErrorNone;
  }

  DisplayBase *display_base = static_cast<DisplayBase *>(intf);
  DisplayError error = display_base->Deinit();
  delete display_base;

  return error;
}

DisplayError CoreImpl::DestroyNullDisplay(DisplayInterface *intf) {
  SCOPE_LOCK(locker_);

  if (!intf) {
    return kErrorParameters;
  }

  delete static_cast<DisplayNull *>(intf);

  return kErrorNone;
}

DisplayError CoreImpl::HandleNullDisplay() {
  // Initializing comp_mgr with default hw resource
  HWResourceInfo hw_resource;
  hw_resource_.push_back(hw_resource);
  DisplayError error = comp_mgr_.Init(hw_resource_, extension_intf_, buffer_allocator_,
                                      socket_handler_);
  if (error != kErrorNone) {
    DLOGW("comp manager initialization failed");
    return error;
  }
  DLOGI("comp manager successfully initialized with default hw resources");
  enable_null_display_ = !comp_mgr_.IsDisplayHWAvailable();
  return kErrorNone;
}

DisplayError CoreImpl::SetMaxBandwidthMode(HWBwModes mode) {
  SCOPE_LOCK(locker_);

  return comp_mgr_.SetMaxBandwidthMode(mode);
}

DisplayError CoreImpl::GetFirstDisplayInterfaceType(HWDisplayInterfaceInfo *hw_disp_info) {
  SCOPE_LOCK(locker_);
  return hw_info_intf_[0]->GetFirstDisplayInterfaceType(hw_disp_info);
}

DisplayError CoreImpl::GetDisplaysStatus(HWDisplaysInfo *hw_displays_info) {
  hw_displays_info->clear();
  demura_lm_masks_.clear();
  // Needed for error-checking in CreateDisplay(int32_t display_id, ...) and getting display-type.
  for (auto hw_info = hw_info_intf_.Begin(); hw_info != hw_info_intf_.End(); hw_info++) {
    HWDisplaysInfo display_infos;
    DisplayError error = hw_info->second->GetDisplaysStatus(&display_infos);
    if (error)
      return error;
    for (const auto &display_info : display_infos) {
      if (display_info.first >= 0 && display_info.second.lm_mask) {
        demura_lm_masks_[static_cast<uint32_t>(display_info.first)] =
            display_info.second.lm_mask;
        DLOGI("DPU%u display %u has local LM mask 0x%x", hw_info->first,
              static_cast<uint32_t>(display_info.first), display_info.second.lm_mask);
      }
    }
    hw_displays_info->insert(display_infos.begin(), display_infos.end());
  }

  // A display may be reported once by every DPU that drives it. Pair only entries with a stable
  // identity; matching by display type alone merges independent non-primary displays.
  std::map<uint32_t, HWDisplayInfo> disp_id_to_dispinfo_map;
  auto same_physical_display = [](const HWDisplayInfo &first, const HWDisplayInfo &second) {
    // Connector IDs are local to a DRM instance and may collide across DPU cards. A panel name
    // is the preferred physical identity. If one side has a name, require both sides to expose
    // the same name instead of falling back to a local connector ID.
    if (!first.panel_name.empty() || !second.panel_name.empty()) {
      if (first.panel_name.empty() || second.panel_name.empty() ||
          first.panel_name != second.panel_name) {
        return false;
      }
    } else if (!first.panel_id || !second.panel_id || first.panel_id != second.panel_id) {
      // Without panel names, a non-zero matching panel ID is the only safe fallback. A missing
      // identity must remain unmerged so independent displays cannot collapse into one.
      return false;
    }

    // Do not merge contradictory identities even when the panel names happen to match.
    if (first.panel_id && second.panel_id && first.panel_id != second.panel_id) {
      return false;
    }
    return true;
  };

  for (auto disp_id_to_disp_info_pair : *hw_displays_info) {
    uint32_t disp_id = disp_id_to_disp_info_pair.first;
    HWDisplayInfo disp_info = disp_id_to_disp_info_pair.second;

    if (disp_info.has_disp_in_other_core) {
      auto matches = [&](const auto &entry) {
        uint32_t candidate_id = entry.first;
        const HWDisplayInfo &candidate = entry.second;
        if (!candidate.has_disp_in_other_core ||
            candidate.display_type != disp_info.display_type) {
          return false;
        }
        uint32_t current_core_map = DisplayId::GetCoreIdMap(disp_id);
        uint32_t candidate_core_map = DisplayId::GetCoreIdMap(candidate_id);
        if (current_core_map & candidate_core_map) {
          return false;
        }
        return same_physical_display(disp_info, candidate);
      };

      auto identity_match = disp_id_to_dispinfo_map.end();
      size_t identity_match_count = 0;
      for (auto it = disp_id_to_dispinfo_map.begin(); it != disp_id_to_dispinfo_map.end(); ++it) {
        if (matches(*it)) {
          identity_match = it;
          ++identity_match_count;
        }
      }
      // A stable identity must produce exactly one partner. Never fall back to connector ID:
      // connector 33 on two DRM cards can represent two different physical DP ports.
      auto match = identity_match_count == 1 ? identity_match : disp_id_to_dispinfo_map.end();
      if (match != disp_id_to_dispinfo_map.end()) {
        uint32_t merged_disp_id = disp_id | match->first;
        HWDisplayInfo merged_disp_info = match->second;
        merged_disp_info.display_id = merged_disp_id;
        merged_disp_info.is_connected = merged_disp_info.is_connected || disp_info.is_connected;
        merged_disp_info.is_primary = merged_disp_info.is_primary || disp_info.is_primary;
        merged_disp_info.has_disp_in_other_core = true;
        if (!merged_disp_info.panel_id) {
          merged_disp_info.panel_id = disp_info.panel_id;
        }
        if (merged_disp_info.panel_name.empty()) {
          merged_disp_info.panel_name = disp_info.panel_name;
        }

        disp_id_to_dispinfo_map.erase(match);
        disp_id_to_dispinfo_map[merged_disp_id] = merged_disp_info;
        continue;
      }

      // If no stable identity is available, keep the entries separate. Multiple same-type
      // non-primary displays must not be collapsed just because their local connector IDs match.
    }

    disp_id_to_dispinfo_map[disp_id] = disp_info;
  }

  hw_displays_info->clear();
  hw_displays_info->insert(disp_id_to_dispinfo_map.begin(), disp_id_to_dispinfo_map.end());

  // Preserve the real encoded display ID as the map key. The key is used by
  // CreateDisplay(), resource reservation, and hotplug lookup paths.
  hw_displays_info_ = *hw_displays_info;

  // Keep the legacy external enumeration contract: callers that iterate the
  // returned map see the primary display first. Do this only on the output
  // copy; hw_displays_info_ above retains the real display-ID keys used by all
  // internal lookups. Swapping values also leaves every non-primary display
  // present, regardless of how many connectors are reported.
  auto primary_it = std::find_if(
      hw_displays_info->begin(), hw_displays_info->end(),
      [](const auto &entry) { return entry.second.is_primary; });
  if (primary_it != hw_displays_info->end() && primary_it != hw_displays_info->begin()) {
    const uint32_t first_key = hw_displays_info->begin()->first;
    const uint32_t primary_key = primary_it->first;
    std::swap((*hw_displays_info)[first_key], (*hw_displays_info)[primary_key]);
  }

  return kErrorNone;
}

DisplayError CoreImpl::GetMaxDisplaysSupported(SDMDisplayType type, int32_t *max_displays) {
  SCOPE_LOCK(locker_);

  // ToDo: Revisit this avoid creating duplicate slot in dual core case
  *max_displays = 0;
  for (auto hw_info = hw_info_intf_.Begin(); hw_info != hw_info_intf_.End(); hw_info++) {
    int32_t tmp;
    DisplayError error = hw_info->second->GetMaxDisplaysSupported(type, &tmp);
    if (error)
      return error;

    *max_displays += tmp;
  }

  return kErrorNone;
}

bool CoreImpl::IsRotatorSupportedFormat(LayerBufferFormat format) {
  SCOPE_LOCK(locker_);
  return comp_mgr_.IsRotatorSupportedFormat(format);
}

void CoreImpl::InitializeSDMUtils() {
  GetUtilsFactory get_sdm_utils_f_ptr = nullptr;
  if (!extension_lib_.Sym(GET_SDM_UTILS_FACTORY,
                          reinterpret_cast<void **>(&get_sdm_utils_f_ptr))) {
    DLOGE("Unable to load symbols, error = %s", extension_lib_.Error());
    return;
  }

  sdm_utils_factory_intf_ = get_sdm_utils_f_ptr();
  sdm_utils_factory_intf_->CreateSDMPropUtils(hw_resource_);
}

DisplayError CoreImpl::ReserveABCResources(std::map<uint32_t, uint8_t> required_demura_fetch_cnt) {
  DisplayError err = kErrorNone;
  int primary_off = 0;
  int secondary_off = 0;
  int available_blocks = 0;

  available_blocks = hw_resource_[0].abc_count;
  Debug::Get()->GetProperty(DISABLE_ABC_PRIMARY, &primary_off);
  Debug::Get()->GetProperty(DISABLE_ABC_SECONDARY, &secondary_off);

  for (auto r = required_demura_fetch_cnt.begin(); r != required_demura_fetch_cnt.end();) {
    HWDisplayInfo &info = hw_displays_info_[r->first];
    DLOGI("[%d] is_primary = %d, p_off = %d, s_off = %d", r->first, info.is_primary, primary_off,
          secondary_off);
    if (info.is_primary && primary_off) {
      r = required_demura_fetch_cnt.erase(r);
      continue;
    } else if (!info.is_primary && secondary_off) {
      r = required_demura_fetch_cnt.erase(r);
      continue;
    }

    if (r->second == 1 || r->second == 2) {
      available_blocks--;
    } else {
      DLOGE("Invaid ABC block request, topology %d", r->second);
      return kErrorResources;
    }

    if (available_blocks < 0) {
      DLOGE("Not enough ABC blocks (%u)", hw_resource_[0].abc_count);
      return kErrorResources;
    }
    ++r;
  }

  for (auto &req : required_demura_fetch_cnt) {
    DLOGI("Reserving ABC resources for [%u] %u", req.first, req.second);
    uint8_t req_cnt = req.second;
    if (req_cnt != 0) {
      DLOGI("[%u] Needs ABC resources %u", req.first, req_cnt);
      // Reserving ABC resources requires knowledge of which rect to reserve
      // based on display type.
      HWDisplayInfo &info = hw_displays_info_[req.first];
      if ((err = comp_mgr_.ReserveABCFetchResources(req.first, info.is_primary, req_cnt)) !=
          kErrorNone) {
        DLOGE("Failed to reserve ABC pipe resources error = %d", err);
        return err;
      }

      demura_display_ids_.push_back(req.first);
    }
  }
  return err;
}

DisplayError CoreImpl::ReserveDemuraResources(MultiDpuDemuraMap required_demura_fetch_cnt) {
  DisplayError err = kErrorNone;
  int primary_off = 0;
  int secondary_off = 0;
  std::vector<uint32_t> newly_reserved_display_ids;

  auto rollback_reservations = [this, &newly_reserved_display_ids]() {
    for (uint32_t display_id : newly_reserved_display_ids) {
      comp_mgr_.FreeDemuraFetchResources(display_id);
    }
    newly_reserved_display_ids.clear();
  };

  Debug::Get()->GetProperty(DISABLE_DEMURA_PRIMARY, &primary_off);
  Debug::Get()->GetProperty(DISABLE_DEMURA_SECONDARY, &secondary_off);

  for (auto r = required_demura_fetch_cnt.begin(); r != required_demura_fetch_cnt.end();) {
    auto display_info = hw_displays_info_.find(r->first);
    if (display_info == hw_displays_info_.end()) {
      DLOGW("Skipping Demura request for undiscovered display %u", r->first);
      r = required_demura_fetch_cnt.erase(r);
      continue;
    }
    const HWDisplayInfo &info = display_info->second;
    DLOGI("[%d] is_primary = %d, p_off = %d, s_off = %d", r->first, info.is_primary, primary_off,
          secondary_off);
    if (info.is_primary && primary_off) {
      r = required_demura_fetch_cnt.erase(r);
      continue;
    } else if (!info.is_primary && secondary_off) {
      r = required_demura_fetch_cnt.erase(r);
      continue;
    }

    if (r->second.empty()) {
      r = required_demura_fetch_cnt.erase(r);
    } else {
      ++r;
    }
  }

  // Reserve primary first, then grant each non-primary independently. A platform may expose
  // more DP connectors than Demura-capable fetch pipes; in that case the extra non-primary
  // displays must keep rendering normally instead of making the primary display lose Demura.
  std::vector<std::pair<uint32_t, std::map<uint32_t, uint8_t>>> ordered_requests;
  ordered_requests.reserve(required_demura_fetch_cnt.size());
  for (const auto &request : required_demura_fetch_cnt) {
    ordered_requests.push_back(request);
  }
  std::stable_sort(ordered_requests.begin(), ordered_requests.end(), [this](const auto &lhs,
                                                                            const auto &rhs) {
    auto lhs_info = hw_displays_info_.find(lhs.first);
    auto rhs_info = hw_displays_info_.find(rhs.first);
    const bool lhs_primary = lhs_info != hw_displays_info_.end() && lhs_info->second.is_primary;
    const bool rhs_primary = rhs_info != hw_displays_info_.end() && rhs_info->second.is_primary;
    return lhs_primary && !rhs_primary;
  });

  // map(display id, map(core_id, count))
  MultiDpuDemuraMap fetch_resource_cnt;
  if ((err = comp_mgr_.GetDemuraFetchResourceCount(&fetch_resource_cnt)) != kErrorNone) {
    DLOGE("Failed to get Demura fetch resource count, error = %d", err);
    return err;
  }

  auto get_splash_resource_count = [&fetch_resource_cnt](uint32_t display_id,
                                                         uint32_t core_id) {
    auto direct = fetch_resource_cnt.find(display_id);
    if (direct != fetch_resource_cnt.end()) {
      auto core_count = direct->second.find(core_id);
      if (core_count != direct->second.end()) {
        return core_count->second;
      }
    }

    // Splash metadata is recorded before SDM merges the per-DPU display IDs.
    // Match each single-DPU entry back to a merged display by core and connector
    // identity instead of treating the merged ID as a new resource owner.
    const uint32_t display_core_map = DisplayId::GetCoreIdMap(display_id);
    if (!(display_core_map & (1U << core_id))) {
      return static_cast<uint8_t>(0);
    }
    uint8_t count = 0;
    for (const auto &entry : fetch_resource_cnt) {
      const uint32_t entry_core_map = DisplayId::GetCoreIdMap(entry.first);
      if (!entry_core_map || !(entry_core_map & (1U << core_id)) ||
          (entry_core_map & ~display_core_map)) {
        continue;
      }

      bool same_display = true;
      for (uint32_t entry_core_id = 0; entry_core_id < 32; ++entry_core_id) {
        if (!(entry_core_map & (1U << entry_core_id))) {
          continue;
        }
        if (DisplayId::GetConnId(entry.first, entry_core_id) !=
            DisplayId::GetConnId(display_id, entry_core_id)) {
          same_display = false;
          break;
        }
      }
      if (!same_display) {
        continue;
      }

      auto core_count = entry.second.find(core_id);
      if (core_count != entry.second.end()) {
        count += core_count->second;
      }
    }
    return count;
  };

  for (const auto &req : ordered_requests) {
    auto display_info = hw_displays_info_.find(req.first);
    const bool is_primary = display_info != hw_displays_info_.end() && display_info->second.is_primary;
    bool skip_display = false;

    for (const auto &core_req : req.second) {
      const uint32_t core_id = core_req.first;
      const uint8_t req_cnt = core_req.second;
      const uint8_t cnt = get_splash_resource_count(req.first, core_id);
      if (req_cnt != cnt && cnt != 0) {
        DLOGE("Cont Splash DPU%u only allocated %u pipes for Demura, but %u is needed for "
              "display %u", core_id, cnt, req_cnt, req.first);
        if (is_primary) {
          // The current display may already have a reservation for an earlier
          // DPU. Release it before rolling back displays completed earlier.
          comp_mgr_.FreeDemuraFetchResources(req.first);
          rollback_reservations();
          return kErrorDriverData;
        }
        skip_display = true;
        break;
      }
      if (req_cnt == 0 || cnt != 0) {
        continue;
      }

      // The topology count is per DPU. A count of two means dual-LM on this
      // DPU only; two separate DPU entries with count one must be reserved as
      // two single-LM requests instead of being collapsed into dual-LM.
      int8_t preferred_rect = -1;
      const uint32_t connector_id = DisplayId::GetConnId(req.first, core_id);
      const uint32_t core_display_id = DisplayId(core_id, connector_id).GetDisplayId();
      if (req_cnt == 1) {
        // A merged display can span multiple DPUs, and each DPU has its own local
        // Demura numbering. Use the mask captured from this DPU's connector instead
        // of reading a role-based or merged-display value.
        int32_t demura_index = -1;
        DisplayError demura_index_error = kErrorCriticalResource;
        const bool valid_core = core_id < hw_resource_.size();
        const auto lm_mask = demura_lm_masks_.find(core_display_id);
        const uint32_t local_lm_mask =
            lm_mask != demura_lm_masks_.end() ? lm_mask->second : 0;
        if (valid_core && hw_resource_[core_id].demura_count && local_lm_mask &&
            !(local_lm_mask & (local_lm_mask - 1))) {
          // The exposed count is not the highest physical index: LM0 + LM2
          // exposes two Demura blocks, but LM2 still selects Demura2.
          uint32_t supported_instances = 0;
          for (const auto &pipe : hw_resource_[core_id].hw_pipes) {
            if (pipe.demura_block_capability > 0) {
              supported_instances |= static_cast<uint32_t>(pipe.demura_block_capability);
            }
          }
          for (uint32_t index = 0; index < 32; index++) {
            if (local_lm_mask & supported_instances & (1U << index)) {
              demura_index = static_cast<int32_t>(index);
              break;
            }
          }
          demura_index_error = demura_index >= 0 ? kErrorNone : kErrorDriverData;
        }
        if (demura_index_error != kErrorNone || demura_index < 0) {
          DLOGE("Unable to resolve local Demura instance for display %u DPU %u connector %u, "
                "error = %d; refusing role-based rect fallback", req.first, core_id,
                connector_id, demura_index_error);
          if (is_primary) {
            comp_mgr_.FreeDemuraFetchResources(req.first);
            rollback_reservations();
            return demura_index_error;
          }
          skip_display = true;
          break;
        }

        // Demura0/2/... use the real DMA pipe (rect0); Demura1/3/... use the
        // virtual DMA pipe (rect1). The index is local to this DPU, so a
        // second DPU's Demura0 must still select rect0.
        preferred_rect = static_cast<int8_t>(demura_index & 1);
        DLOGI("Display %u DPU %u connector %u uses local Demura%d, requesting rect %d", req.first,
              core_id, connector_id, demura_index, preferred_rect);
      } else if (req_cnt != 2) {
        DLOGE("Invalid Demura requirement count %u for display %u DPU %u", req_cnt, req.first,
              core_id);
        if (is_primary) {
          comp_mgr_.FreeDemuraFetchResources(req.first);
          rollback_reservations();
          return kErrorResources;
        }
        skip_display = true;
        break;
      }

      DLOGI("[%u] DPU%u needs Demura resources %u, reserving display ID %u rect %d", req.first,
            core_id, req_cnt, core_display_id, preferred_rect);
      err = comp_mgr_.ReserveDemuraFetchResources(core_display_id, preferred_rect);
      if (err != kErrorNone) {
        if (is_primary) {
          DLOGE("Failed to reserve primary Demura resources for display %u DPU %u error = %d",
                req.first, core_id, err);
          comp_mgr_.FreeDemuraFetchResources(req.first);
          rollback_reservations();
          return err;
        }
        DLOGW("Skipping Demura for non-primary display %u because DPU %u resources are "
              "unavailable, error = %d", req.first, core_id, err);
        skip_display = true;
        break;
      }
    }

    if (skip_display) {
      comp_mgr_.FreeDemuraFetchResources(req.first);
      continue;
    }
    newly_reserved_display_ids.push_back(req.first);
  }

  demura_display_ids_.insert(demura_display_ids_.end(), newly_reserved_display_ids.begin(),
                             newly_reserved_display_ids.end());
  return kErrorNone;
}

DisplayError CoreImpl::ReserveDemuraPipeResources() {
  DisplayError err = kErrorNone;
  int enable = 0;
  int enable_demura = 0, enable_abc = 0;
  if (reserve_done_)
    return kErrorNone;

  Debug::Get()->GetProperty(ENABLE_DEMURA, &enable_demura);
  Debug::Get()->GetProperty(ENABLE_ABC, &enable_abc);
  DLOGI("Feature Enable Demura = %d, ABC = %d", enable_demura, enable_abc);
  enable = (enable_demura | enable_abc) ? 1 : 0;

  if (!enable) {
    comp_mgr_.SetDemuraStatus(false);
    DLOGI("Both ABC and Demura is disabled");
    return kErrorNone;
  }

  comp_mgr_.SetDemuraStatus(true);
  // Collect Demura requirements from every DPU and map each connector back to
  // the full SDM display ID, including the DPU core bit.
  std::map<uint32_t, uint8_t> required_abc_fetch_cnt;
  MultiDpuDemuraMap required_demura_fetch_cnt;
  for (auto hw_info = hw_info_intf_.Begin(); hw_info != hw_info_intf_.End(); hw_info++) {
    std::map<uint32_t, uint8_t> dpu_required_demura_fetch_cnt;
    if ((err = hw_info->second->GetRequiredDemuraFetchResourceCount(
             &dpu_required_demura_fetch_cnt)) != kErrorNone) {
      DLOGE("Unable to get required ABC/demura pipes count for DPU %u", hw_info->first);
      return err;
    }

    for (const auto &requirement : dpu_required_demura_fetch_cnt) {
      uint32_t disp_id = DisplayId(hw_info->first, requirement.first).GetDisplayId();
      for (const auto &display_info : hw_displays_info_) {
        uint32_t display_core_map = DisplayId::GetCoreIdMap(display_info.first);
        if (!(display_core_map & (1U << hw_info->first))) {
          continue;
        }
        if (DisplayId::GetConnId(display_info.first, hw_info->first) == requirement.first) {
          disp_id = display_info.first;
          break;
        }
      }

      if (hw_displays_info_.find(disp_id) == hw_displays_info_.end()) {
        DLOGW("Demura connector DPU%u:%u has no discovered display ID; skipping resource request",
              hw_info->first, requirement.first);
        continue;
      }

      DLOGI("Demura connector DPU%u:%u maps to display %u count %u", hw_info->first,
            requirement.first, disp_id, requirement.second);
      required_abc_fetch_cnt[disp_id] += requirement.second;
      required_demura_fetch_cnt[disp_id][hw_info->first] += requirement.second;
    }
  }

  if (!required_demura_fetch_cnt.size()) {
    DLOGW("ABC/Demura is enabled but no panels support it. Disabling..");
    comp_mgr_.SetDemuraStatus(false);
    return kErrorNone;
  }

  if (enable_abc) {
    if ((err = ReserveABCResources(required_abc_fetch_cnt)) != kErrorNone) {
      DLOGE("Failed to reserve ABC feature resources error = %d", err);
      return err;
    }
  } else if (enable_demura) {
    if ((err = ReserveDemuraResources(required_demura_fetch_cnt)) != kErrorNone) {
      DLOGE("Failed to reserve Demura feature resources error = %d", err);
      return err;
    }

    GetPanelFeatureFactory get_factory_f_ptr = nullptr;
    if (!extension_lib_.Sym(GET_PANEL_FEATURE_FACTORY,
                            reinterpret_cast<void **>(&get_factory_f_ptr))) {
      DLOGE("Unable to load symbols, error = %s", extension_lib_.Error());
      ReleaseDemuraResources();
      comp_mgr_.SetDemuraStatus(false);
      return kErrorUndefined;
    }

    panel_feature_factory_intf_ = get_factory_f_ptr();
    if (!panel_feature_factory_intf_) {
      DLOGE("Failed to create Panel Feature Factory intf");
      ReleaseDemuraResources();
      comp_mgr_.SetDemuraStatus(false);
      return kErrorResources;
    }
    pm_intf_ = panel_feature_factory_intf_->CreateDemuraParserManager(ipc_intf_, buffer_allocator_);
    if (!pm_intf_) {
      DLOGE("Failed to get Parser Manager intf");
      ReleaseDemuraResources();
      comp_mgr_.SetDemuraStatus(false);
      return kErrorResources;
    }

    if (pm_intf_->Init() != 0) {
      DLOGE("Failed to init Parser Manager intf");
      pm_intf_.reset();
      ReleaseDemuraResources();
      comp_mgr_.SetDemuraStatus(false);
      return kErrorResources;
    }
    demura_parser_context_->SetParserManager(pm_intf_);
  }

  reserve_done_ = true;
  return err;
}

// LCOV_EXCL_START
CoreIPCVmCallbackImpl::CoreIPCVmCallbackImpl(std::shared_ptr<IPCIntf> ipc_intf,
                                             HWInfoInterface *hw_info_intf)
    : ipc_intf_(ipc_intf), hw_info_intf_(hw_info_intf) {}

void CoreIPCVmCallbackImpl::Init() {
  if (!ipc_intf_) {
    DLOGW("IPC interface is NULL");
    return;
  }
  GenericPayload in_reg;
  int *cb_hnd_out = nullptr;
  CoreIPCVmCallbackImpl **cb_intf = nullptr;
  int ret = in_reg.CreatePayload<CoreIPCVmCallbackImpl *>(cb_intf);
  if (ret) {
    DLOGE("failed to create the payload for in_reg. Error:%d", ret);
    return;
  }
  *cb_intf = this;
  GenericPayload out_reg;
  ret = out_reg.CreatePayload<int>(cb_hnd_out);
  if (ret) {
    DLOGE("failed to create the payload for out_reg. Error:%d", ret);
    return;
  }

  server_thread_exit_ = false;
  server_thread_ = std::thread(&CoreIPCVmCallbackImpl::OnServerReadyThread, this);

  // wait for thread to start running
  std::unique_lock<std::mutex> lck(server_thread_lock_);
  if (server_thread_ready_cv_.wait_for(lck, std::chrono::milliseconds(100)) ==
      std::cv_status::timeout) {
    DLOGW("server thread ready timeout");
  }

  if ((ret = ipc_intf_->ProcessOps(kIpcOpsRegisterVmCallback, in_reg, &out_reg))) {
    DLOGE("Failed to register vm callback, error = %d", ret);
    return;
  }
  cb_hnd_out_ = *cb_hnd_out;
}

void CoreIPCVmCallbackImpl::Deinit() {
  if (!ipc_intf_) {
    DLOGW("IPC interface is NULL");
    return;
  }
  GenericPayload in_unreg;
  int *cb_hnd_in = nullptr;
  int ret = in_unreg.CreatePayload<int>(cb_hnd_in);
  if (ret) {
    DLOGE("failed to create the payload for in_unreg. Error:%d", ret);
    goto end;
  }

  *cb_hnd_in = cb_hnd_out_;
  if ((ret = ipc_intf_->ProcessOps(kIpcOpsUnRegisterVmCallback, in_unreg, nullptr))) {
    DLOGE("Failed to unregister vm callback, error = %d", ret);
    goto end;
  }

end:
  server_ready_ = false;

  if (server_thread_.joinable()) {
    server_thread_exit_ = true;
    server_thread_cv_.notify_one();
    server_thread_.join();
  }
}

void CoreIPCVmCallbackImpl::OnServerReady() {
  if (server_ready_) {
    DLOGI("Server is ready");
    return;
  }
  server_ready_ = true;
  server_thread_cv_.notify_one();
}

void CoreIPCVmCallbackImpl::OnServerReadyThread() {
  server_thread_ready_cv_.notify_one();

  std::unique_lock<std::mutex> lck(server_thread_lock_);
  while (!server_thread_exit_) {
    server_thread_cv_.wait(lck);

    if (SendPanelBootParams()) {
      DLOGE("Failed to Send SendPanelBootParams");
    }
  }
}

int CoreIPCVmCallbackImpl::SendPanelBootParams() {
  if (!ipc_intf_) {
    DLOGW("IPC interface is NULL");
    return -EINVAL;
  }

  GenericPayload in;
  IPCPanelBootParams *panel_boot_params = nullptr;
  int ret = in.CreatePayload<IPCPanelBootParams>(panel_boot_params);
  if (ret) {
    DLOGW("failed to create the payload for panel boot params Error:%d", ret);
    return ret;
  }

  DisplayError err = hw_info_intf_->GetPanelBootParamString(&panel_boot_params->panel_boot_string);
  if (err != kErrorNone) {
    return -EINVAL;
  }
  if ((ret = ipc_intf_->SetParameter(kIpcParamPanelBoot, in))) {
    DLOGW("Failed to set panel boot params, error = %d", ret);
    return ret;
  }

  return 0;
}

void CoreIPCVmCallbackImpl::OnServerExit() {
  server_ready_ = false;
}
// LCOV_EXCL_STOP

#ifdef PROFILE_COVERAGE_DATA
DisplayError CoreImpl::DumpCodeCoverage() {
  DLOGD("CoreImpl: Flushing Gcov data---");
  __llvm_profile_try_write_file();
  if (!extension_intf_) {
    DLOGE("CoreImpl: extension_intf_ undefined");
    return kErrorUndefined;
  }

  Debug::DumpCodeCoverage();
  extension_intf_->DumpCodeCoverage();
  return kErrorNone;
}
#endif

}  // namespace sdm
