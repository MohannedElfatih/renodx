/*
 * Copyright (C) 2024 Carlos Lopez
 * SPDX-License-Identifier: MIT
 */

#include <include/reshade_api_device.hpp>
#define ImTextureID ImU64

#define DEBUG_LEVEL_0

#include <deps/imgui/imgui.h>
#include <include/reshade.hpp>

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <embed/shaders.h>

#include "../../mods/shader.hpp"
#include "../../mods/swapchain.hpp"
#include "../../utils/bitwise.hpp"
#include "../../utils/descriptor.hpp"
#include "../../utils/pipeline_layout.hpp"
#include "../../utils/platform.hpp"
#include "../../utils/resource.hpp"
#include "../../utils/settings.hpp"
#include "../../utils/shader_dump.hpp"
#include "../../utils/state.hpp"
#include "./shared.h"

namespace {
renodx::mods::shader::CustomShaders custom_shaders = {__ALL_CUSTOM_SHADERS};

ShaderInjectData shader_injection;
const std::string build_date = __DATE__;
const std::string build_time = __TIME__;

std::unordered_set<uint32_t> dumped_tonemapper_shaders = {};

bool HasTonemapperColorGradingLut(reshade::api::command_list* cmd_list) {
  auto* device = cmd_list->get_device();
  if (device == nullptr) return false;

  auto* command_state = renodx::utils::state::GetCurrentState(cmd_list);
  if (command_state == nullptr) return false;
  if (command_state->graphics_pipeline_layout.handle == 0u) return false;

  auto* descriptor_data = renodx::utils::data::Get<renodx::utils::descriptor::DeviceData>(device);
  if (descriptor_data == nullptr) return false;

  bool found_lut = false;
  renodx::utils::pipeline_layout::GetPipelineLayoutData(command_state->graphics_pipeline_layout, [&](const auto* layout_data) {
    const auto& params = layout_data->params;
    for (uint32_t param_index = 0; param_index < params.size() && !found_lut; ++param_index) {
      if (param_index >= command_state->graphics_descriptor_tables.size()) continue;

      const auto& param = params[param_index];
      const auto& table = command_state->graphics_descriptor_tables[param_index];

      uint32_t range_count = 0u;
      const reshade::api::descriptor_range* ranges = nullptr;
      switch (param.type) {
        case reshade::api::pipeline_layout_param_type::descriptor_table:
          if (table.handle == 0u) continue;
          range_count = param.descriptor_table.count;
          ranges = param.descriptor_table.ranges;
          break;
        case reshade::api::pipeline_layout_param_type::descriptor_table_with_static_samplers:
          if (table.handle == 0u) continue;
          range_count = param.descriptor_table_with_static_samplers.count;
          ranges = param.descriptor_table_with_static_samplers.ranges;
          break;
        case reshade::api::pipeline_layout_param_type::push_constants:
        case reshade::api::pipeline_layout_param_type::push_descriptors:
        case reshade::api::pipeline_layout_param_type::push_descriptors_with_ranges:
        case reshade::api::pipeline_layout_param_type::push_descriptors_with_static_samplers:
          continue;
      }

      for (uint32_t range_index = 0; range_index < range_count && !found_lut; ++range_index) {
        const auto& range = ranges[range_index];
        if (range.count == 0u || range.count == UINT32_MAX) continue;
        if (!renodx::utils::bitwise::HasFlag(range.visibility, reshade::api::shader_stage::pixel)) continue;

        switch (range.type) {
          case reshade::api::descriptor_type::shader_resource_view:
          case reshade::api::descriptor_type::sampler_with_resource_view:
            break;
          default:
            continue;
        }

        uint32_t base_offset = 0u;
        reshade::api::descriptor_heap heap = {0u};
        device->get_descriptor_heap_offset(table, range.binding, 0u, &heap, &base_offset);
        if (heap.handle == 0u) continue;

        const std::shared_lock lock(descriptor_data->mutex);
        auto heap_pair = descriptor_data->heaps.find(heap.handle);
        if (heap_pair == descriptor_data->heaps.end()) continue;

        const auto& heap_data = heap_pair->second;
        if (base_offset >= heap_data.size()) continue;

        static constexpr uint32_t MAX_DESCRIPTORS_TO_SCAN = 256u;
        const auto descriptor_count = std::min<uint32_t>(
            {range.count, static_cast<uint32_t>(heap_data.size() - base_offset), MAX_DESCRIPTORS_TO_SCAN});

        for (uint32_t descriptor_index = 0; descriptor_index < descriptor_count; ++descriptor_index) {
          const auto& descriptor = heap_data[base_offset + descriptor_index];
          if (!descriptor.HasResourceView()) continue;
          if (descriptor.resource_view.handle == 0u) continue;

          const auto resource = renodx::utils::resource::GetResourceFromView(device, descriptor.resource_view);
          if (resource.handle == 0u) continue;

          const auto desc = renodx::utils::resource::GetResourceDesc(device, resource);
          if (desc.type != reshade::api::resource_type::texture_3d) continue;
          if (desc.texture.width != 16u || desc.texture.height != 16u || desc.texture.depth_or_layers != 16u) continue;

          found_lut = true;
          break;
        }
      }
    }
  });

  return found_lut;
}

bool DumpTonemapperShader(reshade::api::command_list* cmd_list) {
  auto* shader_state = renodx::utils::shader::GetCurrentState(cmd_list);
  if (shader_state == nullptr) return false;

  auto* pixel_state = renodx::utils::shader::GetCurrentPixelState(shader_state);
  const auto pixel_shader_hash = renodx::utils::shader::GetCurrentPixelShaderHash(pixel_state);
  if (pixel_shader_hash == 0u) return false;
  if (dumped_tonemapper_shaders.contains(pixel_shader_hash)) return false;
  if (!HasTonemapperColorGradingLut(cmd_list)) return false;

  try {
    auto shader_data = renodx::utils::shader::GetShaderData(pixel_state);
    if (!shader_data.has_value()) {
      reshade::log::message(
          reshade::log::level::warning,
          std::format("Darktide tonemapper dump failed: missing shader data for 0x{:08X}", pixel_shader_hash).c_str());
      return false;
    }

    renodx::utils::path::default_output_folder = "renodx";
    renodx::utils::shader::dump::default_dump_folder = "dump";

    const std::string prefix = custom_shaders.contains(pixel_shader_hash) ? "tonemapper_old_" : "tonemapper_new_";
    renodx::utils::shader::dump::DumpShader(
        pixel_shader_hash,
        std::span<uint8_t>(shader_data->data(), shader_data->size()),
        reshade::api::pipeline_subobject_type::pixel_shader,
        prefix,
        cmd_list->get_device()->get_api());

    dumped_tonemapper_shaders.emplace(pixel_shader_hash);

    reshade::log::message(
        reshade::log::level::info,
        std::format("Dumped Darktide tonemapper shader: {}0x{:08X}", prefix, pixel_shader_hash).c_str());
  } catch (...) {
    reshade::log::message(
        reshade::log::level::warning,
        std::format("Darktide tonemapper dump failed: exception for 0x{:08X}", pixel_shader_hash).c_str());
  }

  return false;
}

bool OnDraw(
    reshade::api::command_list* cmd_list,
    uint32_t vertex_count,
    uint32_t instance_count,
    uint32_t first_vertex,
    uint32_t first_instance) {
  return DumpTonemapperShader(cmd_list);
}

bool OnDrawIndexed(
    reshade::api::command_list* cmd_list,
    uint32_t index_count,
    uint32_t instance_count,
    uint32_t first_index,
    int32_t vertex_offset,
    uint32_t first_instance) {
  return DumpTonemapperShader(cmd_list);
}

bool OnDrawOrDispatchIndirect(
    reshade::api::command_list* cmd_list,
    reshade::api::indirect_command type,
    reshade::api::resource buffer,
    uint64_t offset,
    uint32_t draw_count,
    uint32_t stride) {
  switch (type) {
    case reshade::api::indirect_command::dispatch:
    case reshade::api::indirect_command::dispatch_mesh:
    case reshade::api::indirect_command::dispatch_rays:
      return false;
    default:
      return DumpTonemapperShader(cmd_list);
  }
}

renodx::utils::settings::Settings settings = {
    new renodx::utils::settings::Setting{
        .key = "SettingsMode",
        .value_type = renodx::utils::settings::SettingValueType::INTEGER,
        .default_value = 0.f,
        .can_reset = false,
        .label = "Settings Mode",
        .labels = {"Simple", "Advanced"},
        .is_global = true,
    },
    new renodx::utils::settings::Setting{
        .key = "ToneMapType",
        .binding = &RENODX_TONE_MAP_TYPE,
        .value_type = renodx::utils::settings::SettingValueType::INTEGER,
        .default_value = 1.f,
        .can_reset = false,
        .label = "Tone Mapper",
        .section = "Tone Mapping",
        .tooltip = "Sets the tone mapper type",
        .labels = {"Vanilla", "RenoDRT"},
        .parse = [](float value) { return value > 0.f ? 3.f : 0.f; },
    },
    new renodx::utils::settings::Setting{
        .key = "ToneMapPeakNits",
        .binding = &RENODX_PEAK_WHITE_NITS,
        .default_value = 1000.f,
        .can_reset = false,
        .label = "Peak Brightness",
        .section = "Tone Mapping",
        .tooltip = "Sets the value of peak white in nits",
        .min = 48.f,
        .max = 4000.f,
    },
    new renodx::utils::settings::Setting{
        .key = "ToneMapGameNits",
        .binding = &RENODX_DIFFUSE_WHITE_NITS,
        .default_value = 203.f,
        .label = "Game Brightness",
        .section = "Tone Mapping",
        .tooltip = "Sets the value of 100% white in nits",
        .min = 48.f,
        .max = 500.f,
    },
    new renodx::utils::settings::Setting{
        .key = "ToneMapUINits",
        .binding = &RENODX_GRAPHICS_WHITE_NITS,
        .default_value = 203.f,
        .label = "UI Brightness",
        .section = "Tone Mapping",
        .tooltip = "Sets the brightness of UI and HUD elements in nits",
        .min = 48.f,
        .max = 500.f,
    },
    new renodx::utils::settings::Setting{
        .key = "ColorGradeExposure",
        .binding = &RENODX_TONE_MAP_EXPOSURE,
        .default_value = 1.f,
        .label = "Exposure",
        .section = "Color Grading",
        .max = 2.f,
        .format = "%.2f",
        .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
        .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    },
    new renodx::utils::settings::Setting{
        .key = "ColorGradeHighlights",
        .binding = &RENODX_TONE_MAP_HIGHLIGHTS,
        .default_value = 50.f,
        .label = "Highlights",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
        .parse = [](float value) { return value * 0.02f; },
        .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    },
    new renodx::utils::settings::Setting{
        .key = "ColorGradeShadows",
        .binding = &RENODX_TONE_MAP_SHADOWS,
        .default_value = 50.f,
        .label = "Shadows",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
        .parse = [](float value) { return value * 0.02f; },
        .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    },
    new renodx::utils::settings::Setting{
        .key = "ColorGradeContrast",
        .binding = &RENODX_TONE_MAP_CONTRAST,
        .default_value = 50.f,
        .label = "Contrast",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
        .parse = [](float value) { return value * 0.02f; },
        .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    },
    new renodx::utils::settings::Setting{
        .key = "ColorGradeSaturation",
        .binding = &RENODX_TONE_MAP_SATURATION,
        .default_value = 50.f,
        .label = "Saturation",
        .section = "Color Grading",
        .max = 100.f,
        .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
        .parse = [](float value) { return value * 0.02f; },
        .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    },
    // new renodx::utils::settings::Setting{
    //     .key = "ColorGradeHighlightSaturation",
    //     .binding = &RENODX_TONE_MAP_HIGHLIGHT_SATURATION,
    //     .default_value = 50.f,
    //     .label = "Highlight Saturation",
    //     .section = "Color Grading",
    //     .tooltip = "Adds or removes highlight color.",
    //     .max = 100.f,
    //     .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
    //     .parse = [](float value) { return value * 0.02f; },
    //     .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    // },
    // new renodx::utils::settings::Setting{
    //     .key = "ColorGradeBlowout",
    //     .binding = &RENODX_TONE_MAP_BLOWOUT,
    //     .default_value = 0.f,
    //     .label = "Blowout",
    //     .section = "Color Grading",
    //     .tooltip = "Adds highlight desaturation due to overexposure.",
    //     .max = 100.f,
    //     .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
    //     .parse = [](float value) { return (value * 0.01f); },
    //     .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    // },
    // new renodx::utils::settings::Setting{
    //     .key = "ColorGradeFlare",
    //     .binding = &RENODX_TONE_MAP_FLARE,
    //     .default_value = 0.f,
    //     .label = "Flare",
    //     .section = "Color Grading",
    //     .tooltip = "Flare/Glare Compensation",
    //     .max = 100.f,
    //     .is_enabled = []() { return RENODX_TONE_MAP_TYPE != 0; },
    //     .parse = [](float value) { return value * 0.01f; },
    //     .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    // },
    new renodx::utils::settings::Setting{
        .key = "FxSharpness",
        .binding = &CUSTOM_SHARPNESS,
        .default_value = 50.f,
        .label = "CAS Sharpness",
        .section = "Effects",
        .tooltip = "Controls Lilium's CAS Sharpness",
        .max = 100.f,
        .parse = [](float value) { return value == 0.f ? 0.f : value * -0.002; },
        .is_visible = []() { return settings[0]->GetValue() >= 1.f; },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "Github",
        .section = "Links",
        .group = "button-line-1",
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://github.com/clshortfuse/renodx");
        },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "Ritsu's Ko-Fi",
        .section = "Links",
        .group = "button-line-1",
        .tint = 0xFF5F5F,
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://ko-fi.com/ritsucecil");
        },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::BUTTON,
        .label = "ShortFuse's Ko-Fi",
        .section = "Links",
        .group = "button-line-1",
        .tint = 0xFF5F5F,
        .on_change = []() {
          renodx::utils::platform::LaunchURL("https://ko-fi.com/shortfuse");
        },
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::TEXT,
        .label = " - Upscaling must be used (DLSS/FSR/XeSS)!\n"
                 " - AA at native res causes visual bugs\n"
                 " - XeSS users must update the XeSS dll to the latest version, otherwise game will crash\n",
        .section = "Instructions",
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::TEXT,
        .label = "Game mod by Ritsu, RenoDX Framework by ShortFuse.",
        .section = "About",
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::TEXT,
        .label = "Credits to Lilium for CAS!",
        .section = "About",
    },
    new renodx::utils::settings::Setting{
        .value_type = renodx::utils::settings::SettingValueType::TEXT,
        .label = "This build was compiled on " + build_date + " at " + build_time + ".",
        .section = "About",
    },
};

void OnPresetOff() {
  // Keys must match the .key values above exactly; FindSetting is case-sensitive.
  renodx::utils::settings::UpdateSetting("ToneMapType", 0.f);
  renodx::utils::settings::UpdateSetting("ToneMapPeakNits", 203.f);
  renodx::utils::settings::UpdateSetting("ToneMapGameNits", 203.f);
  renodx::utils::settings::UpdateSetting("ToneMapUINits", 203.f);
  renodx::utils::settings::UpdateSetting("ColorGradeExposure", 1.f);
  renodx::utils::settings::UpdateSetting("ColorGradeHighlights", 50.f);
  renodx::utils::settings::UpdateSetting("ColorGradeShadows", 50.f);
  renodx::utils::settings::UpdateSetting("ColorGradeContrast", 50.f);
  renodx::utils::settings::UpdateSetting("ColorGradeSaturation", 50.f);
}

bool fired_on_init_swapchain = false;

// The engine always creates its swap chain through AMD's FSR frame generation wrapper, whether
// frame generation is enabled or not. The wrapper gives the game "replacement" buffers created
// in the format of the real swap chain and copies them into the real back buffer on present.
// Where Streamline's DLSS-G swap chain sits below the wrapper those buffers stay R8G8B8A8 and
// the generic clone rules catch them. Without it they are R10G10B10A2, because the real swap
// chain was upgraded: the game then renders into 10 bits, and the wrapper's copy into the FP16
// clone of the real back buffer is dropped as a format mismatch, which leaves the screen black.
// Give those buffers the same FP16 clone as the swap chain's own buffers.
namespace fsr_swapchain_buffers {

constexpr uint32_t MAX_UNNAMED_CHECKS = 8;

std::mutex mutex;
// <resource handle, view creations seen while the buffer had no debug name>
std::unordered_map<uint64_t, uint32_t> candidates;
std::atomic_uint32_t candidate_count = 0;

bool IsWrapperFormat(reshade::api::format format) {
  return format == reshade::api::format::r10g10b10a2_unorm
         || format == reshade::api::format::r10g10b10a2_typeless;
}

bool IsGameBackBufferViewFormat(reshade::api::format format) {
  return format == reshade::api::format::r8g8b8a8_unorm
         || format == reshade::api::format::r8g8b8a8_unorm_srgb
         || format == reshade::api::format::r8g8b8a8_typeless;
}

std::string GetDebugName(reshade::api::resource resource) {
  // WKPDID_D3DDebugObjectNameW, set by ID3D12Object::SetName
  static constexpr GUID DEBUG_OBJECT_NAME_W = {0x4cca5fd8, 0x921f, 0x42c8, {0x85, 0x66, 0x70, 0xca, 0xf2, 0xa9, 0xb7, 0x41}};
  auto* native = reinterpret_cast<ID3D12Object*>(static_cast<uintptr_t>(resource.handle));  // NOLINT(performance-no-int-to-ptr)
  wchar_t buffer[128] = {};
  UINT size = sizeof(buffer) - sizeof(wchar_t);
  if (FAILED(native->GetPrivateData(DEBUG_OBJECT_NAME_W, &size, buffer))) return "";
  std::string name;
  for (const wchar_t character : buffer) {
    if (character == L'\0') break;
    name += (character < 0x80) ? static_cast<char>(character) : '?';
  }
  return name;
}

void OnInitResource(
    reshade::api::device* device,
    const reshade::api::resource_desc& desc,
    const reshade::api::subresource_data* initial_data,
    reshade::api::resource_usage initial_state,
    reshade::api::resource resource) {
  if (desc.type != reshade::api::resource_type::texture_2d) return;
  if (!IsWrapperFormat(desc.texture.format)) return;
  if (device->get_api() != reshade::api::device_api::d3d12) return;

  auto* data = renodx::utils::data::Get<renodx::mods::swapchain::DeviceData>(device);
  if (data == nullptr) return;
  {
    const std::shared_lock lock(data->mutex);
    const auto& swapchain_desc = data->primary_swapchain_resource_desc;
    if (swapchain_desc.type == reshade::api::resource_type::unknown) return;
    if (!IsWrapperFormat(swapchain_desc.texture.format)) return;
    if (desc.texture.width != swapchain_desc.texture.width
        || desc.texture.height != swapchain_desc.texture.height) return;
  }

  const std::unique_lock lock(mutex);
  candidates[resource.handle] = 0u;
  candidate_count = static_cast<uint32_t>(candidates.size());
}

void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource) {
  if (candidate_count == 0u) return;
  const std::unique_lock lock(mutex);
  if (candidates.erase(resource.handle) != 0u) {
    candidate_count = static_cast<uint32_t>(candidates.size());
  }
}

// Runs before the resource upgrade handler, which reads the clone target set here.
bool OnCreateResourceView(
    reshade::api::device* device,
    reshade::api::resource resource,
    reshade::api::resource_usage usage_type,
    reshade::api::resource_view_desc& desc) {
  if (candidate_count == 0u) return false;
  if (resource.handle == 0u) return false;
  {
    const std::unique_lock lock(mutex);
    if (!candidates.contains(resource.handle)) return false;
  }

  const auto name = GetDebugName(resource);
  const bool is_named_wrapper_buffer = name.starts_with("AMD FSR ");
  const bool is_unnamed_back_buffer_view = name.empty() && IsGameBackBufferViewFormat(desc.format);
  const bool is_wrapper_buffer = is_named_wrapper_buffer || is_unnamed_back_buffer_view;

  {
    const std::unique_lock lock(mutex);
    auto it = candidates.find(resource.handle);
    if (it == candidates.end()) return false;
    // An unnamed buffer may still get a view that identifies it.
    const bool keep_watching = !is_wrapper_buffer && name.empty() && (++it->second < MAX_UNNAMED_CHECKS);
    if (!keep_watching) {
      candidates.erase(it);
      candidate_count = static_cast<uint32_t>(candidates.size());
    }
  }
  if (!is_wrapper_buffer) return false;

  auto* data = renodx::utils::data::Get<renodx::mods::swapchain::DeviceData>(device);
  if (data == nullptr) return false;
  if (!renodx::mods::swapchain::use_resource_cloning || data->swap_chain_proxy_pixel_shader.empty()) return false;

  bool applied = false;
  reshade::api::resource_desc resource_desc = {};
  renodx::utils::resource::UpdateResourceInfo(resource, [&](renodx::utils::resource::ResourceInfo* info) {
    if (info->destroyed || info->is_swap_chain || info->is_clone) return;
    if (info->clone_target != nullptr || info->upgrade_target != nullptr) return;
    info->clone_target = &data->swap_chain_clone_info;
    info->clone_enabled = true;
    info->clone_can_deactivate = false;
    resource_desc = info->desc;
    applied = true;
  });
  if (!applied) return false;

  std::stringstream s;
  s << "FSR swap chain wrapper buffer " << PRINT_PTR(resource.handle);
  s << " (" << (name.empty() ? "unnamed" : name.c_str());
  s << ", " << resource_desc.texture.width << "x" << resource_desc.texture.height;
  s << ", " << resource_desc.texture.format;
  s << ") now renders through an FP16 clone like the swap chain buffers";
  reshade::log::message(reshade::log::level::info, s.str().c_str());
  return false;
}

}  // namespace fsr_swapchain_buffers

void OnInitSwapchain(reshade::api::swapchain* swapchain, bool resize) {
  if (fired_on_init_swapchain) return;
  fired_on_init_swapchain = true;
  auto peak = renodx::utils::swapchain::GetPeakNits(swapchain);
  if (peak.has_value()) {
    settings[2]->default_value = peak.value();
    settings[2]->can_reset = true;
  }
}

}  // namespace

extern "C" __declspec(dllexport) constexpr const char* NAME = "RenoDX";
extern "C" __declspec(dllexport) constexpr const char* DESCRIPTION = "RenoDX Darktide";

BOOL APIENTRY DllMain(HMODULE h_module, DWORD fdw_reason, LPVOID lpv_reserved) {
  switch (fdw_reason) {
    case DLL_PROCESS_ATTACH:
      if (!reshade::register_addon(h_module)) return FALSE;
      reshade::register_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
      // Must be registered before the swapchain mod so it runs ahead of the resource upgrade handlers.
      reshade::register_event<reshade::addon_event::init_resource>(fsr_swapchain_buffers::OnInitResource);
      reshade::register_event<reshade::addon_event::destroy_resource>(fsr_swapchain_buffers::OnDestroyResource);
      reshade::register_event<reshade::addon_event::create_resource_view>(fsr_swapchain_buffers::OnCreateResourceView);
      // Dump tonemappers
      // reshade::register_event<reshade::addon_event::draw>(OnDraw);
      // reshade::register_event<reshade::addon_event::draw_indexed>(OnDrawIndexed);
      // reshade::register_event<reshade::addon_event::draw_or_dispatch_indirect>(OnDrawOrDispatchIndirect);
      // while (IsDebuggerPresent() == 0) Sleep(100);
      renodx::mods::shader::on_create_pipeline_layout = [](auto, auto params) {
        return params.size() <= 15;
      };

      renodx::mods::shader::force_pipeline_cloning = true;
      renodx::mods::shader::expected_constant_buffer_space = 50;
      renodx::mods::swapchain::expected_constant_buffer_space = 50;

      renodx::mods::shader::expected_constant_buffer_index = 13;
      renodx::mods::swapchain::expected_constant_buffer_index = 13;

      renodx::mods::swapchain::swap_chain_proxy_vertex_shader = __swap_chain_proxy_vertex_shader;
      renodx::mods::swapchain::swap_chain_proxy_pixel_shader = __swap_chain_proxy_pixel_shader;
      // renodx::mods::swapchain::swap_chain_proxy_format = reshade::api::format::r10g10b10a2_unorm;
      renodx::mods::swapchain::SetUseHDR10(true);

      renodx::mods::shader::allow_multiple_push_constants = true;
      renodx::mods::swapchain::use_resource_cloning = true;

      // renodx::utils::descriptor::trace_descriptor_tables = true;
      // renodx::utils::shader::use_shader_cache = true;
      // renodx::mods::shader::use_pipeline_layout_cloning = false;

      renodx::mods::swapchain::resource_upgrade_infos.push_back({
          .old_format = reshade::api::format::r8g8b8a8_typeless,
          .new_format = reshade::api::format::r16g16b16a16_float,
          .use_resource_view_cloning = true,
      });

      renodx::mods::swapchain::resource_upgrade_infos.push_back({
          .old_format = reshade::api::format::r8g8b8a8_unorm,
          .new_format = reshade::api::format::r16g16b16a16_float,
          .use_resource_view_cloning = true,
      });

      // Causes glitches
      // renodx::mods::swapchain::resource_upgrade_infos.push_back({
      //     .old_format = reshade::api::format::r10g10b10a2_unorm,
      //     .new_format = reshade::api::format::r16g16b16a16_float,
      //     .use_resource_view_cloning = true,
      //     .aspect_ratio = renodx::mods::swapchain::SwapChainUpgradeTarget::BACK_BUFFER,
      //     .usage_include = reshade::api::resource_usage::render_target,
      // });
      break;
    case DLL_PROCESS_DETACH:
      reshade::unregister_event<reshade::addon_event::init_swapchain>(OnInitSwapchain);
      reshade::unregister_event<reshade::addon_event::init_resource>(fsr_swapchain_buffers::OnInitResource);
      reshade::unregister_event<reshade::addon_event::destroy_resource>(fsr_swapchain_buffers::OnDestroyResource);
      reshade::unregister_event<reshade::addon_event::create_resource_view>(fsr_swapchain_buffers::OnCreateResourceView);
      // reshade::unregister_event<reshade::addon_event::draw>(OnDraw);
      // reshade::unregister_event<reshade::addon_event::draw_indexed>(OnDrawIndexed);
      // reshade::unregister_event<reshade::addon_event::draw_or_dispatch_indirect>(OnDrawOrDispatchIndirect);
      reshade::unregister_addon(h_module);
      break;
  }
  // renodx::utils::state::Use(fdw_reason);
  // renodx::utils::descriptor::Use(fdw_reason);
  renodx::utils::settings::Use(fdw_reason, &settings, &OnPresetOff);
  renodx::mods::swapchain::Use(fdw_reason, &shader_injection);
  renodx::mods::shader::Use(fdw_reason, custom_shaders, &shader_injection);

  return TRUE;
}