#include <algorithm>
#include <api/runtime_socket.hpp>
#include <cctype>
#include <immer/array_transient.hpp>
#include <immer/map_transient.hpp>
#include <map>
#include <platforms/hw.hpp>
#include <sessions/common.hpp>
#include <sessions/handlers.hpp>

namespace wolf::core::sessions {

void start_runner(std::shared_ptr<events::Runner> runner,
                  std::shared_ptr<events::devices_atom_queue> plugged_devices_queue,
                  immer::box<RunnerArgs> args) {
  // Lives as long as the runner does; closing it removes the socket and what the session still holds
  std::unique_ptr<api::SessionRuntimeSocket> runtime_socket;

  /* Setup devices paths */
  auto all_devices = immer::array_transient<std::string>();

  /* Setup mounted paths */
  immer::array_transient<std::pair<std::string, std::string>> mounted_paths;

  /* Setup environment paths */
  immer::map_transient<std::string, std::string> full_env;
  full_env.set("XDG_RUNTIME_DIR", args->xdg_runtime_dir);
  full_env.set("WOLF_SESSION_ID", args->session_id);

  auto pulse_sink_name = fmt::format("{}{}", VIRTUAL_SINK_PREFIX, args->session_id);
  auto audio_server_name = args->audio_server ? audio::get_server_name(args->audio_server->server) : "";
  // TODO: properly separate XDG_RUNTIME_DIR from <pulse socket path>
  // for example on my dev machine it's ${XDG_RUNTIME_DIR}/pulse/native
  // but we know that on our images it's ${XDG_RUNTIME_DIR}/pulse-socket so this should be fine..
  auto audio_server_on_host = std::filesystem::path(args->host->host_xdg_runtime_dir) /
                              std::filesystem::path(audio_server_name).filename();
  full_env.set("PULSE_SINK", pulse_sink_name);
  full_env.set("PULSE_SOURCE", pulse_sink_name + ".monitor");
  full_env.set("PULSE_SERVER", audio_server_name);
  mounted_paths.push_back({audio_server_on_host, audio_server_name});

  full_env.set("GAMESCOPE_WIDTH", std::to_string(args->video_settings.width));
  full_env.set("GAMESCOPE_HEIGHT", std::to_string(args->video_settings.height));
  full_env.set("GAMESCOPE_REFRESH", std::to_string(args->video_settings.refresh_rate));
  full_env.set("WOLF_VIDEO_BUFFER_CAPS", args->video_settings.video_producer_buffer_caps);

  if (auto w_display = args->wayland_display.get()) {
    auto socket_name = virtual_display::get_wayland_socket_name(*w_display);
    auto local_wayland_socket = std::filesystem::path(args->xdg_runtime_dir) / socket_name;
    auto host_wayland_socket = std::filesystem::path(args->host->host_xdg_runtime_dir) / socket_name;
    mounted_paths.push_back({host_wayland_socket, local_wayland_socket});
    full_env.set("WAYLAND_DISPLAY", socket_name);
  }

  /* Adding custom state folder */
  mounted_paths.push_back({args->app_host_state_folder, "/home/retro"});

  /* GPU specific adjustments */
  auto render_node = args->video_settings.runner_render_node;
  auto additional_devices = linked_devices(render_node);
  std::copy(additional_devices.begin(), additional_devices.end(), std::back_inserter(all_devices));

  auto gpu_vendor = get_vendor(render_node);
  if (gpu_vendor == NVIDIA) {
    if (auto driver_volume = utils::get_env("NVIDIA_DRIVER_VOLUME_NAME")) {
      logs::log(logs::info, "Mounting nvidia driver {}:/usr/nvidia", driver_volume);
      mounted_paths.push_back({driver_volume, "/usr/nvidia"});
    }
  } else if (gpu_vendor == INTEL) {
    full_env.set("INTEL_DEBUG", "norbc"); // see: https://github.com/games-on-whales/wolf/issues/50
  }

  full_env.set("PUID", std::to_string(args->client_settings->run_uid));
  full_env.set("PGID", std::to_string(args->client_settings->run_gid));

  // Add fake-udev and udev mounts
  mounted_paths.push_back(
      {std::filesystem::path(args->host->host_base_state_folder) / "fake-udev", "/usr/bin/fake-udev"});
  mounted_paths.push_back({std::filesystem::path(args->app_host_state_folder) / "udev", "/run/udev/"});

  // Apps that opt in (WOLF_FAKE_UINPUT=1, see runners/docker.cpp) can create their own uinput
  // devices (e.g. Steam Input): give them the fake-uinput shim, the real /dev/uinput and the control
  // socket. The shim asks Wolf to do the privileged mknod + fake-udev, so the container stays
  // otherwise unprivileged (docs: dev/fake-uinput).
  if (runner->needs_fake_uinput()) {
    // startup.sh ships one library per loader $PLATFORM under <state>/fake-uinput (x86_64 and i686 for
    // Steam's 32-bit client, aarch64, ...). Each is mounted under a Wolf-owned prefix instead of the
    // image's own library directories, which differ per distro (Debian multiarch, /usr/lib64, ...),
    // and LD_PRELOAD names the file with $PLATFORM so the loader picks the matching one per process.
    // Not via LD_LIBRARY_PATH on purpose: that would override the app's own and break Steam's runtime.
    // $PLATFORM is not always the architecture name: on x86_64 glibc reports "haswell" or "xeon_phi" for
    // Intel CPUs of that class, so the 64-bit library is also mounted under those names.
    const std::filesystem::path shim_prefix = "/usr/lib/wolf/fake-uinput";
    const std::map<std::string, std::vector<std::string>> platform_aliases = {{"x86_64", {"haswell", "xeon_phi"}}};
    std::error_code ec;
    for (const auto &entry :
         std::filesystem::directory_iterator(std::filesystem::path(args->host->local_base_state_folder) / "fake-uinput",
                                             ec)) {
      auto lib = entry.path() / "libfake-uinput.so";
      if (entry.is_directory(ec) && std::filesystem::exists(lib, ec)) {
        const auto arch = entry.path().filename();
        const auto host_lib = std::filesystem::path(args->host->host_base_state_folder) / "fake-uinput" / arch /
                              "libfake-uinput.so";
        mounted_paths.push_back({host_lib, shim_prefix / arch / "libfake-uinput.so"});
        if (auto aliases = platform_aliases.find(arch.string()); aliases != platform_aliases.end()) {
          for (const auto &alias : aliases->second)
            mounted_paths.push_back({host_lib, shim_prefix / alias / "libfake-uinput.so"});
        }
      }
    }
    full_env.set("LD_PRELOAD", (shim_prefix / "$PLATFORM" / "libfake-uinput.so").string());

    if (std::filesystem::exists("/dev/uinput"))
      all_devices.push_back("/dev/uinput");

    // Each session gets a socket of its own, mounted into this container only: the session a request
    // belongs to is the one the socket was made for, so an app cannot plug a device into another
    // session. Not wolf.sock either: this one serves nothing but the shim's plug/unplug. It lives under
    // the state folder, kept out of the runtime directory so that no mount of that directory can expose
    // it to another session.
    const auto socket_name = fmt::format("wolf-runtime-{}.sock", args->session_id);
    const auto local_socket = std::filesystem::path(args->host->local_base_state_folder) / "runtime" / socket_name;
    const bool safe_id = std::all_of(args->session_id.begin(), args->session_id.end(), [](char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
    });
    std::error_code mkdir_ec;
    std::filesystem::create_directories(local_socket.parent_path(), mkdir_ec);
    std::filesystem::permissions(local_socket.parent_path(),
                                 std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace,
                                 mkdir_ec);
    if (safe_id && local_socket.string().size() < 100) {
      runtime_socket = api::SessionRuntimeSocket::open(
          args->session_id,
          local_socket,
          [queue = plugged_devices_queue](events::PlugDeviceEvent ev) {
            queue->push(immer::box<events::PlugDeviceEvent>(std::move(ev)));
          },
          [bus = args->ev_bus](events::UnplugDeviceEvent ev) {
            bus->fire_event(immer::box<events::UnplugDeviceEvent>(std::move(ev)));
          },
          args->client_settings->run_uid,
          args->client_settings->run_gid);
    }
    if (runtime_socket) {
      // In /tmp, not /run: Steam's 64-bit client runs in pressure-vessel, which gives it a /run of its
      // own (and /var/run points there) but shares /tmp, so a socket under /run is not there for it.
      const auto container_socket = "/tmp/.wolf-runtime.sock";
      mounted_paths.push_back(
          {std::filesystem::path(args->host->host_base_state_folder) / "runtime" / socket_name, container_socket});
      full_env.set("WOLF_FAKE_UINPUT_SOCKET", container_socket);
    } else {
      logs::log(logs::warning,
                "[FAKE-UINPUT] no runtime socket for session {}: apps in it won't be able to create their own "
                "virtual devices",
                args->session_id);
    }
  }

  /* Finally run the app, this will stop here until over */
  runner->run(args->session_id,
              args->app_local_state_folder,
              args->host->host_xdg_runtime_dir,
              plugged_devices_queue,
              all_devices.persistent(),
              mounted_paths.persistent(),
              full_env.persistent(),
              render_node);

  if (args->audio_server && args->audio_sink) {
    logs::log(logs::debug, "[STREAM_SESSION] Remove virtual audio sink");
    audio::delete_virtual_sink(args->audio_server->server, args->audio_sink);
  }
}

} // namespace wolf::core::sessions
