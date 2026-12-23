#include <cerrno>
#include <cstring>
#include <events/events.hpp>
#include <events/reflectors.hpp>
#include <filesystem>
#include <fstream>
#include <gst/gstelementfactory.h>
#include <gst/gstregistry.h>
#include <platforms/hw.hpp>
#include <range/v3/view.hpp>
#include <regex>
#include <rfl/toml.hpp>
#include <sstream>
#include <state/config.hpp>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan-probe.hpp>

namespace state {

/**
 * A bit of magic here, it'll load up the default/config.toml via Cmake (look for `make_includable`)
 */
constexpr char const *default_toml =
#include "default/config.include.toml"

    ;

using namespace std::literals;
using namespace wolf::config;

namespace {

/**
 * Replaces the content of `source` without ever exposing a partially written file.
 *
 * The new content is written to a temporary file (a fixed `source + ".tmp"` name: callers either hold
 * the config mutex or this is the initial load) which is then renamed over the destination; a crash, a
 * full disk or a concurrent reader will see either the old or the new file, never a truncated one.
 *
 * When `source` is a bind-mount point (a single bind-mounted file) rename can't replace it, so the
 * content is written in place instead. The config mutex serialises writers, so those writes can't interleave.
 */
bool write_in_place(const std::string &file, std::string_view content) {
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out.write(content.data(), content.size());
  out.close();
  return !out.fail();
}

std::optional<std::string> read_file_content(const std::string &file) {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    return std::nullopt;
  }
  std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  if (in.bad()) {
    return std::nullopt;
  }
  return content;
}

/**
 * Gives `tmp_file` the permission bits and owner of `source` (if it exists), so that replacing the config
 * doesn't silently turn e.g. a 0600 file owned by the host user into a 0644 root-owned one.
 * Changing the owner needs privileges: when that isn't allowed the file keeps Wolf's user.
 */
void copy_file_metadata(const std::string &source, const std::string &tmp_file) {
  struct stat st {};
  if (::stat(source.c_str(), &st) != 0) {
    return; // New file: nothing to preserve
  }
  if (::chown(tmp_file.c_str(), st.st_uid, st.st_gid) != 0 && errno != EPERM) {
    logs::log(logs::warning, "[CONFIG] Unable to preserve the owner of {}: {}", source, std::strerror(errno));
  }
  // chmod after chown: chown may clear setuid/setgid bits
  if (::chmod(tmp_file.c_str(), st.st_mode & 07777) != 0) {
    logs::log(logs::warning, "[CONFIG] Unable to preserve the permissions of {}: {}", source, std::strerror(errno));
  }
}

void save_config(const std::string &source, const WolfConfig &cfg) {
  detail::save_file_atomically(source, rfl::toml::write(cfg));
}

} // namespace

namespace detail {

AtomicSaveOps real_atomic_save_ops() {
  AtomicSaveOps ops;
  ops.rename_file = [](const std::string &from, const std::string &to) {
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    return ec;
  };
  ops.write_in_place = [](const std::string &file, std::string_view content) { return write_in_place(file, content); };
  ops.read_file = [](const std::string &file) { return read_file_content(file); };
  return ops;
}

void save_file_atomically(const std::string &source, std::string_view content, const AtomicSaveOps &ops) {
  namespace fs = std::filesystem;
  auto tmp_file = source + ".tmp";
  {
    std::ofstream out(tmp_file, std::ios::binary | std::ios::trunc);
    out.write(content.data(), content.size());
    out.close();
    if (out.fail()) {
      std::error_code remove_ec;
      fs::remove(tmp_file, remove_ec);
      throw std::runtime_error(fmt::format("Unable to write {}", tmp_file));
    }
  }
  copy_file_metadata(source, tmp_file);

  std::error_code ec = ops.rename_file(tmp_file, source);
  if (ec) {
    std::error_code remove_ec;
    if (ec == std::errc::device_or_resource_busy || ec == std::errc::cross_device_link) {
      logs::log(logs::warning,
                "[CONFIG] Unable to atomically replace {} ({}), it is probably bind-mounted as a single file: "
                "writing it in place",
                source,
                ec.message());
      // Keep the previous content to restore it if the in-place write fails; the complete new content
      // stays in tmp_file until the in-place write succeeds. A source that cannot be read is left
      // untouched: without a valid backup there is nothing safe to restore after a failed write.
      auto previous = ops.read_file(source);
      if (!previous) {
        throw std::runtime_error(fmt::format("Unable to read {}, new content kept in {}", source, tmp_file));
      }
      if (!ops.write_in_place(source, content)) {
        ops.write_in_place(source, *previous);
        throw std::runtime_error(fmt::format("Unable to write {}, new content kept in {}", source, tmp_file));
      }
      fs::remove(tmp_file, remove_ec);
      return;
    }
    fs::remove(tmp_file, remove_ec);
    throw std::runtime_error(fmt::format("Unable to replace {}: {}", source, ec.message()));
  }
}

void save_file_atomically(const std::string &source, std::string_view content) {
  save_file_atomically(source, content, real_atomic_save_ops());
}

} // namespace detail

void create_default(const std::string &source) {
  std::ofstream out_file;
  out_file.open(source);
  out_file << "# A unique identifier for this host" << std::endl;
  out_file << "uuid = \"" << gen_uuid() << "\"" << std::endl;
  out_file << default_toml;
  out_file.close();
}

static Encoder encoder_type(const GstEncoder &settings) {
  switch (utils::hash(settings.plugin_name)) {
  case (utils::hash("nvcodec")):
    return NVIDIA;
  case (utils::hash("vaapi")):
  case (utils::hash("va")):
    return VAAPI;
  case (utils::hash("vulkan")):
    return VULKAN;
  case (utils::hash("qsv")):
    return QUICKSYNC;
  case (utils::hash("applemedia")):
    return APPLE;
  case (utils::hash("x264")):
  case (utils::hash("x265")):
  case (utils::hash("aom")):
    return SOFTWARE;
  }
  logs::log(logs::warning, "Unrecognised Gstreamer plugin name: {}", settings.plugin_name);
  return UNKNOWN;
}

static bool is_available(const GPU_VENDOR &gpu_vendor,
                         std::string_view encoder_node,
                         std::string_view tech,
                         const GstEncoder &settings) {
  if (auto plugin = gst_registry_find_plugin(gst_registry_get(), settings.plugin_name.c_str())) {
    gst_object_unref(plugin);
    return std::all_of(
        settings.check_elements.begin(),
        settings.check_elements.end(),
        [settings, gpu_vendor, &encoder_node, tech](const auto &el_name) {
          auto encoder_vendor = encoder_type(settings);
          // The Vulkan elements register when ANY device in the system can encode the
          // codec, so on multi-GPU hosts they must be checked against the selected GPU
          // or they get picked for a GPU that cannot encode (e.g. no AV1 encode).
          if (encoder_vendor == VULKAN && !vulkan_probe::supports_video_encode(encoder_node, tech)) {
            logs::log(logs::debug,
                      "Skipping VULKAN {} encoder: the GPU behind {} cannot encode it",
                      tech,
                      encoder_node);
            return false;
          }
          // Is the selected GPU vendor compatible with the encoder?
          // (Particularly useful when using multiple GPUs, e.g. nvcodec might be available but user
          // wants to encode using the Intel GPU)
          if (encoder_vendor == NVIDIA && gpu_vendor != GPU_VENDOR::NVIDIA) {
            logs::log(logs::debug, "Skipping NVIDIA encoder, not a NVIDIA GPU ({})", (int)gpu_vendor);
          } else if (encoder_vendor == VAAPI && (gpu_vendor != GPU_VENDOR::INTEL && gpu_vendor != GPU_VENDOR::AMD)) {
            logs::log(logs::debug, "Skipping VAAPI encoder, not an Intel or AMD GPU ({})", (int)gpu_vendor);
          } else if (encoder_vendor == QUICKSYNC && gpu_vendor != GPU_VENDOR::INTEL) {
            logs::log(logs::debug, "Skipping QUICKSYNC encoder, not an Intel GPU ({})", (int)gpu_vendor);
          }
          // Can Gstreamer instantiate the element? This will only work if all the drivers are in place
          else if (auto el = gst_element_factory_make(el_name.c_str(), nullptr)) {
            gst_object_unref(el);
            return true;
          }

          return false;
        });
  }
  return false;
}

/**
 * GstVA registers the elements of the first VA device without a device suffix (ex: `vapostproc`) and the elements of
 * every other device with its render node in the name (ex: `varenderD129postproc`).
 * Returns the name of the element bound to the given render node, falling back to the unsuffixed one.
 */
static std::string get_va_element_name(std::string_view element, std::string_view render_node) {
  auto node_name = get_render_node_name(render_node);
  if (!node_name.empty()) {
    auto device_element = fmt::format("va{}{}", node_name, element);
    if (auto factory = gst_element_factory_find(device_element.c_str())) {
      gst_object_unref(factory);
      return device_element;
    }
  }
  return fmt::format("va{}", element);
}

std::optional<GstEncoder> get_encoder(std::string_view tech,
                                      std::string_view encoder_node,
                                      const std::vector<GstEncoder> &encoders,
                                      const GPU_VENDOR &vendor) {
  auto default_is_available = std::bind(is_available, vendor, encoder_node, tech, std::placeholders::_1);
  auto encoder = std::find_if(encoders.begin(), encoders.end(), default_is_available);
  if (encoder != std::end(encoders)) {
    auto encoder_node_name = get_render_node_name(encoder_node);
    if (encoder_type(*encoder) == VAAPI && encoder_node_name != "renderD128") {
      auto possible_vaapi_plugin = fmt::format("va{}{}enc", encoder_node_name, tech);
      auto possible_encoder = GstEncoder{.plugin_name = encoder->plugin_name,
                                         .check_elements = {possible_vaapi_plugin, "vapostproc"},
                                         .video_params = encoder->video_params,
                                         .video_params_zero_copy = encoder->video_params_zero_copy,
                                         .encoder_pipeline = encoder->encoder_pipeline};
      logs::log(logs::debug, "Checking if {} is available", possible_vaapi_plugin);
      if (is_available(vendor, encoder_node, tech, possible_encoder)) {
        possible_encoder.encoder_pipeline = std::regex_replace(possible_encoder.encoder_pipeline,
                                                               std::regex(fmt::format("va{}enc", tech)),
                                                               possible_vaapi_plugin);
        logs::log(logs::info, "Detected multiple VAAPI capable devices, using {} encoder", possible_vaapi_plugin);
        return possible_encoder;
      }
    }
    if (encoder_type(*encoder) == NVIDIA && encoder_node_name != "renderD128") {
      // TODO: do the same trick for Nvidia and nvh265device{dev-number}enc we have to get that dev-number though..
    }
    logs::log(logs::info, "Using {} encoder: {}", tech, encoder->plugin_name);
    if (encoder_type(*encoder) == SOFTWARE) {
      logs::log(logs::warning, "Software {} encoder detected", tech);
    }
    return *encoder;
  }
  return std::nullopt;
}

/**
 * ID is used by Moonlight to uniquely identify the app.
 * We have to change it if we change something that will be displayed
 */
std::string generate_app_id(const BaseApp &app) {
  auto hash = utils::hash(app.icon_png_path.value_or("") + app.title);
  // Value must be truncated to signed 32-bit range due to client limitations
  return std::to_string(abs((int32_t)hash));
}

/* Video params for apps that don't run the virtual compositor while the Vulkan
 * encoders are selected: their zero-copy params start with vulkanscale over caps on
 * memory:VulkanImage, which a CPU-generated source can neither parse next to its
 * own caps filter nor negotiate from system memory. videoconvertscale
 * adapts the format and the session resolution in the raw domain and
 * vulkanupload allocates the joint multi-planar NV12 image with
 * VIDEO_ENCODE_SRC usage the Vulkan encoders require (it honors their
 * allocation query). The {width}/{height} placeholders are substituted at
 * session time together with the rest of the pipeline. */
static const std::string VULKAN_SOFTWARE_BRIDGE =
    "videoconvertscale !\nvulkanupload !\n"
    "video/x-raw(memory:VulkanImage), format=NV12, width={width}, height={height}, pixel-aspect-ratio=1/1";

std::shared_ptr<immer::atom<immer::vector<immer::box<events::App>>>>
parse_apps(const std::vector<BaseApp> &apps,
           const std::string &default_app_render_node,
           const std::string &default_gst_render_node,
           const BaseAppVideoOverride &default_video_settings,
           const std::string &h264_video_params,
           const std::string &hevc_video_params,
           const std::string &av1_video_params,
           const std::string &vulkan_software_bridge,
           const BaseAppAudioOverride &default_audio_settings,
           SessionsAtoms running_sessions,
           const std::shared_ptr<events::EventBusType> &ev_bus) {

  auto parsed_apps =
      apps |                                             //
      ranges::views::transform([&](const BaseApp &app) { //
        auto app_render_node = app.render_node.value_or(default_app_render_node);
        if (app_render_node != default_gst_render_node) {
          logs::log(logs::warning,
                    "App {} render node ({}) doesn't match the default GPU ({})",
                    app.title,
                    app_render_node,
                    default_gst_render_node);
          // TODO: allow user to override gst_render_node
        }
        auto app_video_settings = app.video.value_or(default_video_settings);
        auto app_audio_settings = app.audio.value_or(default_audio_settings);

        /* Apps that don't run the virtual compositor feed their own (CPU generated)
         * frames into the encoder. The Vulkan zero-copy params start with vulkanscale
         * over caps on memory:VulkanImage, which such a source can neither parse next
         * to its own caps filter nor negotiate from system memory: bridge them with
         * videoconvertscale + vulkanupload, which allocates the joint multi-planar
         * NV12 image with VIDEO_ENCODE_SRC usage the Vulkan encoders require. An
         * explicit per-app video_params override still wins. */
        auto bridge_needed = !app.start_virtual_compositor.value_or(true) && !vulkan_software_bridge.empty();
        auto app_video_params =
            app_video_settings.video_params.value_or(bridge_needed ? vulkan_software_bridge : h264_video_params);

        auto h264_gst_pipeline = fmt::format(
            "{} !\n{} !\n{} !\n{}", //
            app_video_settings.source.value_or(default_video_settings.source.value()),
            app_video_params,
            app_video_settings.h264_encoder.value_or(default_video_settings.h264_encoder.value()),
            app_video_settings.sink.value_or(default_video_settings.sink.value()));

        auto hevc_gst_pipeline =
            default_video_settings.hevc_encoder.has_value()
                ? fmt::format("{} !\n{} !\n{} !\n{}", //
                              app_video_settings.source.value_or(default_video_settings.source.value()),
                              app_video_settings.video_params.value_or(bridge_needed ? vulkan_software_bridge
                                                                                     : hevc_video_params),
                              app_video_settings.hevc_encoder.value_or(default_video_settings.hevc_encoder.value()),
                              app_video_settings.sink.value_or(default_video_settings.sink.value()))
                : "";

        auto av1_gst_pipeline =
            default_video_settings.av1_encoder.has_value()
                ? fmt::format("{} !\n{} !\n{} !\n{}", //
                              app_video_settings.source.value_or(default_video_settings.source.value()),
                              app_video_settings.video_params.value_or(bridge_needed ? vulkan_software_bridge
                                                                                     : av1_video_params),
                              app_video_settings.av1_encoder.value_or(default_video_settings.av1_encoder.value()),
                              app_video_settings.sink.value_or(default_video_settings.sink.value()))
                : "";

        auto opus_gst_pipeline = fmt::format(
            "{} !\n{} !\n{} !\n{}", //
            app_audio_settings.source.value_or(default_audio_settings.source.value()),
            app_audio_settings.audio_params.value_or(default_audio_settings.audio_params.value()),
            app_audio_settings.opus_encoder.value_or(default_audio_settings.opus_encoder.value()),
            app_audio_settings.sink.value_or(default_audio_settings.sink.value()));

        return immer::box<events::App>{
            events::App{.base = {.title = app.title,
                                 .id = generate_app_id(app),
                                 .support_hdr = false,
                                 .icon_png_path = app.icon_png_path},
                        .video_producer_buffer_caps = default_video_settings.producer_buffer_caps.value(),
                        .h264_gst_pipeline = h264_gst_pipeline,
                        .hevc_gst_pipeline = hevc_gst_pipeline,
                        .av1_gst_pipeline = av1_gst_pipeline,
                        .render_node = app_render_node,

                        .opus_gst_pipeline = opus_gst_pipeline,
                        .start_virtual_compositor = app.start_virtual_compositor.value_or(true),
                        .start_audio_server = app.start_audio_server.value_or(true),
                        .runner = get_runner(app.runner, ev_bus)}};
      }) |                                                  //
      ranges::to<immer::vector<immer::box<events::App>>>(); //

  return std::make_shared<immer::atom<immer::vector<immer::box<events::App>>>>(parsed_apps);
}

Config load_or_default(const std::string &source,
                       const std::shared_ptr<events::EventBusType> &ev_bus,
                       SessionsAtoms running_sessions) {
  if (!file_exist(source)) {
    logs::log(logs::warning, "Unable to open config file: {}, creating one using defaults", source);
    create_default(source);
  }

  // First check the version of the config file
  auto base_cfg = rfl::toml::load<BaseConfig, rfl::DefaultIfMissing>(source).value();
  auto version = base_cfg.config_version.value_or(0);
  if (version <= 7) {
    logs::log(logs::warning, "Found old config file (v{}), migrating to v8", version);
    auto backup = source + ".v" + std::to_string(version) + ".old";
    std::filesystem::rename(source, backup);
    auto old_cfg = toml::parse_file(backup);
    create_default(source);
    auto new_cfg = toml::parse_file(source);
    new_cfg.insert_or_assign("hostname", old_cfg.at("hostname"));
    new_cfg.insert_or_assign("uuid", old_cfg.at("uuid"));
    new_cfg.insert_or_assign("paired_clients", old_cfg.at("paired_clients"));
    if (old_cfg.contains("profiles")) {
      new_cfg.insert_or_assign("profiles", old_cfg.at("profiles"));
    } else if (old_cfg.contains("apps")) {
      auto moonlight_profile = new_cfg["profiles"].as_array()->at(0).as_table();
      new_cfg.insert_or_assign(
          "profiles",
          toml::array{*moonlight_profile,
                      toml::table({{"id", "user"}, {"name", "User"}, {"apps", old_cfg.at("apps")}})});
    }
    std::ostringstream new_cfg_str;
    new_cfg_str << new_cfg;
    detail::save_file_atomically(source, new_cfg_str.str());
    logs::log(logs::debug, "Migrated config from v{} to v8", version);
  }

  // Will throw if the config is invalid
  auto cfg = rfl::toml::load<WolfConfig, rfl::DefaultIfMissing>(source).value();

  auto default_gst_video_settings = cfg.gstreamer.video;
  auto default_gst_audio_settings = cfg.gstreamer.audio;
  if (default_gst_video_settings.default_source.find("name=interpipesrc") == std::string::npos) {
    logs::log(logs::debug, "Found interpipesrc without name, adding it");
    default_gst_video_settings.default_source =
        default_gst_video_settings.default_source.replace(0, 12, "interpipesrc name=interpipesrc_{}_video");
  }
  if (default_gst_audio_settings.default_source.find("name=interpipesrc") == std::string::npos) {
    logs::log(logs::debug, "Found interpipesrc without name, adding it");
    default_gst_audio_settings.default_source =
        default_gst_audio_settings.default_source.replace(0, 12, "interpipesrc name=interpipesrc_{}_audio");
  }

  auto default_gst_encoder_settings = default_gst_video_settings.defaults;
  bool use_zero_copy = utils::get_env("WOLF_USE_ZERO_COPY", "") != std::string("FALSE");

  auto default_app_render_node = utils::get_env("WOLF_RENDER_NODE", "/dev/dri/renderD128");
  auto default_gst_render_node = utils::get_env("WOLF_ENCODER_NODE", default_app_render_node);
  auto vendor = get_vendor(default_gst_render_node);
  if (vendor == GPU_VENDOR::UNKNOWN) {
    logs::log(logs::warning, "Unable to detect GPU vendor, disabling zero copy pipeline.");
    use_zero_copy = false;
  }

  /* The Vulkan encoders only have a zero-copy path in Wolf: waylanddisplaysrc does
   * the RGBA to NV12 conversion and vulkanscale resizes the frame on the GPU when it
   * doesn't match the client's resolution, so there is no conversion segment to fall
   * back to. Without zero copy, drop them so CUDA/VA take over. */
  if (!use_zero_copy) {
    logs::log(logs::info, "Zero copy disabled: skipping the Vulkan encoders");
    auto without_vulkan = [](std::vector<GstEncoder> encoders) {
      encoders.erase(std::remove_if(encoders.begin(),
                                    encoders.end(),
                                    [](const GstEncoder &encoder) { return encoder_type(encoder) == VULKAN; }),
                     encoders.end());
      return encoders;
    };
    default_gst_video_settings.h264_encoders = without_vulkan(default_gst_video_settings.h264_encoders);
    default_gst_video_settings.hevc_encoders = without_vulkan(default_gst_video_settings.hevc_encoders);
    default_gst_video_settings.av1_encoders = without_vulkan(default_gst_video_settings.av1_encoders);
  }

  /* Automatically pick the best encoders */
  auto h264_encoder = get_encoder("h264", default_gst_render_node, default_gst_video_settings.h264_encoders, vendor);
  if (!h264_encoder) {
    throw std::runtime_error(
        "Unable to find a compatible H.264 encoder, please check [[gstreamer.video.h264_encoders]] "
        "in your config.toml or your Gstreamer installation");
  }
  auto hevc_encoder = get_encoder("h265", default_gst_render_node, default_gst_video_settings.hevc_encoders, vendor);
  auto av1_encoder = get_encoder("av1", default_gst_render_node, default_gst_video_settings.av1_encoders, vendor);

  /* The producer buffer caps are shared by every codec and follow the H264 encoder:
   * when it feeds Vulkan images to the encoders, every other codec must encode those
   * too (no other encoder family consumes memory:VulkanImage). Rather than building a
   * broken pipeline, disable the mismatching codecs; clients fall back to H264/HEVC. */
  if (encoder_type(*h264_encoder) == VULKAN) {
    if (hevc_encoder && encoder_type(*hevc_encoder) != VULKAN) {
      logs::log(logs::warning, "Disabling HEVC: the H264 encoder uses Vulkan images, the HEVC encoder does not");
      hevc_encoder.reset();
    }
    if (av1_encoder && encoder_type(*av1_encoder) != VULKAN) {
      logs::log(logs::warning, "Disabling AV1: the H264 encoder uses Vulkan images, the AV1 encoder does not");
      av1_encoder.reset();
    }
  }

  /* Get paired clients */
  auto paired_clients =
      cfg.paired_clients                                                                                      //
      | ranges::views::transform([](const PairedClient &client) { return immer::box<PairedClient>{client}; }) //
      | ranges::to<immer::vector<immer::box<PairedClient>>>();

  auto default_base_video = BaseAppVideoOverride{.source = default_gst_video_settings.default_source,
                                                 .sink = default_gst_video_settings.default_sink,
                                                 .producer_buffer_caps = "video/x-raw"};
  auto default_base_audio = BaseAppAudioOverride{.source = default_gst_audio_settings.default_source,
                                                 .audio_params = default_gst_audio_settings.default_audio_params,
                                                 .opus_encoder = default_gst_audio_settings.default_opus_encoder,
                                                 .sink = default_gst_audio_settings.default_sink};

  auto video_encoder = encoder_type(*h264_encoder);
  auto va_postproc = get_va_element_name("postproc", default_gst_render_node);
  if (use_zero_copy) {
    switch (video_encoder) {
    case NVIDIA: {
      default_base_video.producer_buffer_caps = "video/x-raw(memory:CUDAMemory)";
      break;
    }
    case VULKAN: {
      default_base_video.producer_buffer_caps = "video/x-raw(memory:VulkanImage),format=NV12";
      break;
    }
    case VAAPI:
    case QUICKSYNC: {
      // The DMA formats (and modifiers) are device specific: they have to come from the postproc bound to the
      // selected render node, otherwise the producer caps won't intersect with what the compositor can export.
      auto required_caps = gstreamer::get_dma_caps(va_postproc);
      logs::log(logs::debug, "Required DMA formats for {}: {}", va_postproc, required_caps);
      auto gst_caps = required_caps | //
                      ranges::views::remove_if([](const std::string &cap) {
                        // TODO: HDR isn't supported by Wolf yet (so we remove P010 and AR30 format)
                        return cap.find("P010") != std::string::npos || cap.find("AR30") != std::string::npos ||
                               // We also remove formats that are padded with spaces since they need escaping
                               cap.find(" ") != std::string::npos;
                      }) | //
                      ranges::to<std::vector>();
      if (gst_caps.empty()) {
        logs::log(logs::warning,
                  "Unable to find any compatible DMA formats for {}, disabling zero copy pipeline.",
                  va_postproc);
        use_zero_copy = false;
      } else {
        default_base_video.producer_buffer_caps =
            fmt::format("video/x-raw(memory:DMABuf), drm-format={{{}}}", utils::join(gst_caps, ","));
      }
      break;
    }
    default: {
    }
    }
  }

  logs::log(logs::info,
            "Using {} pipeline on {} ({})",
            use_zero_copy ? "zero copy" : "legacy",
            get_vendor_name(vendor),
            default_gst_render_node);

  default_base_video.h264_encoder = h264_encoder.value().encoder_pipeline;
  if (hevc_encoder) {
    default_base_video.hevc_encoder = hevc_encoder.value().encoder_pipeline;
  } else {
    logs::log(logs::warning, "Unable to find an HEVC encoder, disabling it");
  }

  if (av1_encoder) {
    default_base_video.av1_encoder = av1_encoder.value().encoder_pipeline;
  } else {
    logs::log(logs::warning, "Unable to find an AV1 encoder, disabling it");
  }

  auto empty_enc = GstEncoderDefault{};
  auto default_h264 = utils::get_optional(default_gst_encoder_settings, h264_encoder.value_or(GstEncoder{}).plugin_name)
                          .value_or(empty_enc);
  auto default_hevc = utils::get_optional(default_gst_encoder_settings, hevc_encoder.value_or(GstEncoder{}).plugin_name)
                          .value_or(empty_enc);
  auto default_av1 = utils::get_optional(default_gst_encoder_settings, av1_encoder.value_or(GstEncoder{}).plugin_name)
                         .value_or(empty_enc);

  // The default video params use `vapostproc`, which is bound to the first VA device; when encoding on a different
  // device make sure that frames are processed (and allocated) on the same GPU as the encoder.
  auto bind_va_postproc = [&va_postproc](const std::string &params) {
    return std::regex_replace(params, std::regex(R"(\bvapostproc\b)"), va_postproc);
  };

  auto h264_video_params = bind_va_postproc(
      use_zero_copy ? h264_encoder->video_params_zero_copy.value_or(default_h264.video_params_zero_copy)
                    : h264_encoder->video_params.value_or(default_h264.video_params));

  std::string hevc_video_params;
  if (hevc_encoder) {
    hevc_video_params = bind_va_postproc(
        use_zero_copy ? hevc_encoder->video_params_zero_copy.value_or(default_hevc.video_params_zero_copy)
                      : hevc_encoder->video_params.value_or(default_hevc.video_params));
  }

  std::string av1_video_params;
  if (av1_encoder) {
    av1_video_params = bind_va_postproc(
        use_zero_copy ? av1_encoder->video_params_zero_copy.value_or(default_av1.video_params_zero_copy)
                      : av1_encoder->video_params.value_or(default_av1.video_params));
  }

  auto clients_atom = std::make_shared<immer::atom<PairedClientList>>(paired_clients);

  /* Get profiles, for each app defined will merge with default settings */
  auto profiles = cfg.profiles | //
                  ranges::views::transform([&](const Profile &profile) {
                    return events::Profile{
                        .id = profile.id,
                        .name = profile.name.value_or(""),
                        .icon_png_path = profile.icon_png_path.value_or(""),
                        .pin = profile.pin,
                        .apps = parse_apps(profile.apps,
                                           default_app_render_node,
                                           default_gst_render_node,
                                           default_base_video,
                                           h264_video_params,
                                           hevc_video_params,
                                           av1_video_params,
                                           encoder_type(*h264_encoder) == VULKAN ? VULKAN_SOFTWARE_BRIDGE : "",
                                           default_base_audio,
                                           running_sessions,
                                           ev_bus)};
                  }) |
                  ranges::to<ProfilesList>();
  auto profiles_atom = std::make_shared<immer::atom<ProfilesList>>(profiles);

  return Config{.uuid = cfg.uuid,
                .hostname = cfg.hostname,
                .config_source = source,
                .support_hevc = hevc_encoder.has_value(),
                .support_av1 = av1_encoder.has_value() && encoder_type(*av1_encoder) != SOFTWARE,
                .paired_clients = clients_atom,
                .profiles = profiles_atom};
}

void pair(const Config &cfg, const PairedClient &client) {
  std::lock_guard lock(*cfg.config_file_mutex);
  // Update TOML
  auto tml = rfl::toml::load<WolfConfig, rfl::DefaultIfMissing>(cfg.config_source).value();
  tml.paired_clients.push_back(client);
  save_config(cfg.config_source, tml);

  // Update in-memory state only after the file has been saved
  cfg.paired_clients->update([&client](const PairedClientList &paired_clients) {
    // Removing the client if already present (see: https://github.com/games-on-whales/wolf/issues/211)
    auto filtered_clients = paired_clients                                               //
                            | ranges::views::filter([&client](auto paired_client) {      //
                                return paired_client->client_cert != client.client_cert; //
                              })                                                         //
                            | ranges::to<PairedClientList>();                            //
    return filtered_clients.push_back(client);
  });
}

void unpair(const Config &cfg, const PairedClient &client) {
  std::lock_guard lock(*cfg.config_file_mutex);
  // Update TOML
  auto tml = rfl::toml::load<WolfConfig, rfl::DefaultIfMissing>(cfg.config_source).value();
  tml.paired_clients.erase(std::remove_if(tml.paired_clients.begin(),
                                          tml.paired_clients.end(),
                                          [&client](const auto &v) { return v.client_cert == client.client_cert; }),
                           tml.paired_clients.end());
  save_config(cfg.config_source, tml);

  // Update in-memory state only after the file has been saved
  cfg.paired_clients->update([&client](const PairedClientList &paired_clients) {
    return paired_clients                                               //
           | ranges::views::filter([&client](auto paired_client) {      //
               return paired_client->client_cert != client.client_cert; //
             })                                                         //
           | ranges::to<PairedClientList>();                            //
  });
}

bool update_client_settings(const Config &cfg,
                            std::size_t client_id,
                            const std::function<PairedClient(const PairedClient &)> &update_fn) {
  std::lock_guard lock(*cfg.config_file_mutex);

  auto paired_clients = cfg.paired_clients->load();
  auto found =
      std::find_if(paired_clients->begin(), paired_clients->end(), [client_id](const immer::box<PairedClient> &client) {
        return get_client_id(*client) == client_id;
      });
  if (found == paired_clients->end()) {
    return false;
  }

  auto updated_client = update_fn(**found);
  auto update_client_fn = [&](immer::box<PairedClient> client) -> immer::box<PairedClient> {
    if (get_client_id(client) == client_id) {
      return immer::box<PairedClient>(updated_client);
    }
    return client;
  };

  // Update the TOML file
  auto tml = rfl::toml::load<WolfConfig, rfl::DefaultIfMissing>(cfg.config_source).value();

  tml.paired_clients = tml.paired_clients |                         //
                       ranges::views::transform(update_client_fn) | //
                       ranges::to<std::vector<PairedClient>>();

  // Save back to file
  save_config(cfg.config_source, tml);

  // Update in-memory state only after the file has been saved
  cfg.paired_clients->update([&](const PairedClientList &paired_clients) {
    return paired_clients |                             //
           ranges::views::transform(update_client_fn) | //
           ranges::to<PairedClientList>();
  });

  return true;
}

void update_client_settings(const Config &cfg, std::size_t client_id, const PairedClient &updated_client) {
  update_client_settings(cfg, client_id, [&updated_client](const PairedClient &) { return updated_client; });
}

void update_profiles(const Config &cfg, const std::function<ProfilesList(const ProfilesList &)> &update_fn) {
  std::lock_guard lock(*cfg.config_file_mutex);

  auto current_profiles = cfg.profiles->load().get();
  auto new_profiles = update_fn(current_profiles);

  auto tml = rfl::toml::load<WolfConfig, rfl::DefaultIfMissing>(cfg.config_source).value();
  tml.profiles = new_profiles | //
                 ranges::views::transform([](const immer::box<events::Profile> &p) {
                   return Profile{
                       .id = p->id,
                       .name = p->name,
                       .icon_png_path = p->icon_png_path,
                       .pin = p->pin,
                       .apps = p->apps->load().get() | //
                               ranges::views::transform([](const immer::box<events::App> &app) {
                                 return BaseApp{.title = app->base.title,
                                                .icon_png_path = app->base.icon_png_path,
                                                .render_node = app->render_node,
                                                .start_virtual_compositor = app->start_virtual_compositor,
                                                .start_audio_server = app->start_audio_server,
                                                .runner = app->runner->serialize()};
                               }) | //
                               ranges::to_vector,
                   };
                 }) | //
                 ranges::to_vector;
  save_config(cfg.config_source, tml);

  // Update in-memory state only after the file has been saved
  cfg.profiles->store(new_profiles);
}

void update_profiles(const Config &cfg, const ProfilesList &profiles) {
  update_profiles(cfg, [&profiles](const ProfilesList &) { return profiles; });
}

} // namespace state