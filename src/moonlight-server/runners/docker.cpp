#include <runners/docker.hpp>

#include <algorithm>

namespace wolf::core::docker {

void create_udev_hw_files(std::filesystem::path base_hw_db_path,
                          std::vector<std::pair<std::string, std::vector<std::string>>> udev_hw_db_entries) {
  for (const auto &[filename, content] : udev_hw_db_entries) {
    auto host_file_path = (base_hw_db_path / filename).string();
    logs::log(logs::debug, "[DOCKER] Writing hwdb file: {}", host_file_path);
    std::ofstream host_file(host_file_path);
    host_file << utils::join(content, "\n");
    host_file.close();
  }
}

/**
 * @brief returns the major number associated with the requested device type (if found)
 * Internally will read /proc/devices line by line and return the first match
 */
static std::optional<std::string> get_device_major(std::string_view type) {
  std::ifstream devices_file("/proc/devices");
  std::string line;
  while (std::getline(devices_file, line)) {
    if (line.find(type) != std::string::npos) {
      // Example line: "244 hidraw" or " 13 input" (note the leading space)
      line.erase(line.begin(),
                 std::find_if(line.begin(), line.end(), [](unsigned char ch) { return ch >= '0' && ch <= '9'; }));
      return line.substr(0, line.find(' '));
    }
  }
  return std::nullopt;
}

std::vector<std::map<std::string, std::string>>
hidraw_events_first(std::vector<std::map<std::string, std::string>> udev_events) {
  std::stable_partition(udev_events.begin(), udev_events.end(), [](const auto &udev_ev) {
    auto subsystem = udev_ev.find("SUBSYSTEM");
    return subsystem != udev_ev.end() && subsystem->second == "hidraw";
  });
  return udev_events;
}

std::string fake_udev_command(const std::map<std::string, std::string> &udev_ev) {
  auto cmd = fmt::format("fake-udev -m {}", base64_encode(map_to_string(udev_ev)));
  if (auto subsystem = udev_ev.find("SUBSYSTEM"); subsystem != udev_ev.end()) {
    cmd += fmt::format(" --udev-subsystem {}", subsystem->second);
  }
  return cmd;
}

std::string drop_mknod_capability(std::string_view create_json) {
  auto parsed_json = utils::parse_json(create_json).as_object();
  json::object host_config;
  if (auto host_config_ptr = parsed_json.if_contains("HostConfig"); host_config_ptr && host_config_ptr->is_object()) {
    host_config = host_config_ptr->as_object();
  }
  if (auto privileged = host_config.if_contains("Privileged");
      privileged && privileged->is_bool() && privileged->as_bool()) {
    return std::string(create_json);
  }

  auto is_mknod = [](const json::value &cap) {
    if (!cap.is_string()) {
      return false;
    }
    auto name = utils::to_lower(cap.as_string());
    return name == "mknod" || name == "cap_mknod";
  };
  if (auto cap_add = host_config.if_contains("CapAdd"); cap_add && cap_add->is_array()) {
    auto &caps = cap_add->as_array();
    caps.erase(std::remove_if(caps.begin(), caps.end(), is_mknod), caps.end());
  }
  auto cap_drop = host_config.if_contains("CapDrop");
  if (!cap_drop || !cap_drop->is_array()) {
    host_config["CapDrop"] = json::array{};
    cap_drop = host_config.if_contains("CapDrop");
  }
  if (std::none_of(cap_drop->as_array().begin(), cap_drop->as_array().end(), is_mknod)) {
    cap_drop->as_array().emplace_back("MKNOD");
  }

  parsed_json["HostConfig"] = host_config;
  return boost::json::serialize(parsed_json);
}

void RunDocker::run(std::string_view session_id,
                    std::string_view app_state_folder,
                    std::string_view host_xdg_runtime_dir,
                    std::shared_ptr<events::devices_atom_queue> plugged_devices_queue,
                    const immer::array<std::string> &virtual_inputs,
                    const immer::array<std::pair<std::string, std::string>> &paths,
                    const immer::map<std::string, std::string> &env_variables,
                    std::string_view render_node) {

  std::vector<std::string> full_env;
  full_env.insert(full_env.end(), this->container.env.begin(), this->container.env.end());
  for (const auto &env_var : env_variables) {
    full_env.push_back(fmt::format("{}={}", env_var.first, env_var.second));
  }

  std::vector<Device> devices;
  devices.insert(devices.end(), this->container.devices.begin(), this->container.devices.end());
  for (const auto &v_input : virtual_inputs) {
    devices.push_back(Device{.path_on_host = to_string(v_input),
                             .path_in_container = to_string(v_input),
                             .cgroup_permission = "mrw"});
  }

  std::vector<MountPoint> mounts;
  mounts.insert(mounts.end(), this->container.mounts.begin(), this->container.mounts.end());
  for (const auto &path : paths) {
    mounts.insert(mounts.end(), MountPoint{.source = path.first, .destination = path.second, .mode = "rw"});
  }

  // Fake udev
  auto udev_base_path = std::filesystem::path(app_state_folder) / "udev";
  auto hw_db_path = udev_base_path / "data";
  auto fake_udev_cli_path = std::string(utils::get_env("WOLF_DOCKER_FAKE_UDEV_PATH", ""));
  bool use_fake_udev = !fake_udev_cli_path.empty() || std::filesystem::exists(fake_udev_cli_path);
  if (use_fake_udev) {
    logs::log(logs::debug, "[DOCKER] Using fake-udev, creating {}", hw_db_path.string());
    std::filesystem::create_directories(hw_db_path);

    // Check if /run/udev/control exists
    auto udev_ctrl_path = udev_base_path / "control";
    if (!std::filesystem::exists(udev_ctrl_path)) {
      if (auto control_file = std::ofstream(udev_ctrl_path)) {
        control_file.close();
        std::filesystem::permissions(udev_ctrl_path, std::filesystem::perms::all); // set 777
      }
    }
  } else {
    logs::log(logs::warning,
              "[DOCKER] Unable to use fake-udev, check the env variable WOLF_DOCKER_FAKE_UDEV_PATH and the file at {}",
              fake_udev_cli_path);
  }

  // Add equivalent of --gpu=all if on NVIDIA without the custom driver volume
  auto final_json_opts = this->base_create_json;
  if (get_vendor(render_node) == NVIDIA && !utils::get_env("NVIDIA_DRIVER_VOLUME_NAME")) {
    logs::log(logs::info, "NVIDIA_DRIVER_VOLUME_NAME not set, assuming nvidia driver toolkit is installed..");
    {
      auto parsed_json = utils::parse_json(final_json_opts).as_object();
      auto default_gpu_config = boost::json::array{                    // [
                                                   boost::json::object{// {
                                                                       {"DeviceIDs", {"all"}},
                                                                       {"Capabilities", boost::json::array{{"gpu"}}}}};
      if (auto host_config_ptr = parsed_json.if_contains("HostConfig")) {
        auto host_config = host_config_ptr->as_object();
        if (host_config.find("DeviceRequests") == host_config.end()) {
          host_config["DeviceRequests"] = default_gpu_config;
          host_config["Runtime"] = "nvidia";
          parsed_json["HostConfig"] = host_config;
          final_json_opts = boost::json::serialize(parsed_json);
        } else {
          logs::log(logs::debug, "DeviceRequests manually set in base_create_json, skipping..");
        }
      } else {
        logs::log(logs::warning, "HostConfig not found in base_create_json.");
        parsed_json["HostConfig"] = boost::json::object{{"DeviceRequests", default_gpu_config}, {"Runtime", "nvidia"}};
        final_json_opts = boost::json::serialize(parsed_json);
      }
    }

    // Setup -e NVIDIA_VISIBLE_DEVICES=all  -e NVIDIA_DRIVER_CAPABILITIES=all if not present
    {
      auto nvd_env = std::find_if(full_env.begin(), full_env.end(), [](const std::string &env) {
        return env.find("NVIDIA_VISIBLE_DEVICES") != std::string::npos;
      });
      if (nvd_env == full_env.end()) {
        full_env.push_back("NVIDIA_VISIBLE_DEVICES=all");
      }

      auto nvd_caps_env = std::find_if(full_env.begin(), full_env.end(), [](const std::string &env) {
        return env.find("NVIDIA_DRIVER_CAPABILITIES") != std::string::npos;
      });
      if (nvd_caps_env == full_env.end()) {
        full_env.push_back("NVIDIA_DRIVER_CAPABILITIES=all");
      }
    }
  }

  { // Setup Wolf socket path (if the runner needs it, and it hasn't been overridden via ENV)
    auto socket_path_container_env = std::find_if(full_env.begin(), full_env.end(), [](const std::string &env) {
      return env.find("WOLF_SOCKET_PATH") != std::string::npos;
    });
    if (!get_env("WOLF_SOCKET_PATH") && socket_path_container_env != full_env.end()) {
      // Change the associated mount point to pick up the right path from the host
      for (auto &mount : mounts) {
        if (mount.destination.find("wolf.sock") != std::string::npos) {
          mount.source = std::filesystem::path(host_xdg_runtime_dir) / "wolf.sock";
          break;
        }
      }
    }
  }

  // when creating a virtual DualSense device we need to also mount a `/dev/hidraw*` device.
  // unfortunately hidraw devices use dynamically assigned major numbers rather than static ones
  // so we'll get the major number from reading `/proc/devices` for `hidraw` and `input`
  // and set the right entries in `DeviceCgroupRules`
  {
    auto hidraw_major = get_device_major("hidraw");
    auto input_major = get_device_major("input");
    if (hidraw_major && input_major) {
      logs::log(logs::debug,
                "[DOCKER] Setting DeviceCgroupRules for hidraw:{} and input:{}",
                *hidraw_major,
                *input_major);
      auto parsed_json = utils::parse_json(final_json_opts).as_object();
      if (auto host_config_ptr = parsed_json.if_contains("HostConfig")) {
        auto host_config = host_config_ptr->as_object();
        host_config["DeviceCgroupRules"] = json::array{
            fmt::format("c {}:* rwm", *hidraw_major),
            fmt::format("c {}:* rwm", *input_major),
        };
        parsed_json["HostConfig"] = host_config;
      } else {
        parsed_json["HostConfig"] = json::object{
            {"DeviceCgroupRules",
             json::array{
                 fmt::format("c {}:* rwm", *hidraw_major),
                 fmt::format("c {}:* rwm", *input_major),
             }},
        };
      }
      final_json_opts = boost::json::serialize(parsed_json);
    } else {
      logs::log(logs::warning, "[DOCKER] Failed to get major numbers for hidraw and input");
    }
  }

  // Device nodes are created by the privileged exec in the plug handler below, so the app never needs CAP_MKNOD.
  // Combined with the rules above it would let a root process in the app create and open any input or hidraw device,
  // including other sessions' and the host's.
  final_json_opts = drop_mknod_capability(final_json_opts);

  logs::log(logs::debug, "[DOCKER] Container options: {}", final_json_opts);

  Container new_container = {.id = "",
                             .name = fmt::format("{}_{}", this->container.name, session_id),
                             .image = this->container.image,
                             .status = CREATED,
                             .ports = this->container.ports,
                             .mounts = mounts,
                             .devices = devices,
                             .env = full_env};

  if (auto docker_container = docker_api.create(new_container, final_json_opts)) {
    auto container_id = docker_container->id;
    docker_api.start_by_id(container_id);

    logs::log(logs::info, "[DOCKER] Starting container: {}", docker_container->name);
    logs::log(logs::debug, "[DOCKER] Starting container: {}", *docker_container);

    std::string inspected_hostname;
    if (auto inspected = docker_api.get_by_id(container_id)) {
      inspected_hostname = inspected->hostname;
      this->ev_bus->fire_event(immer::box<events::DockerContainerCreated>{events::DockerContainerCreated{
          .container_id = container_id,
          .hostname = inspected->hostname,
          .session_id = std::string(session_id),
      }});
    } else {
      logs::log(logs::warning, "[DOCKER] Unable to inspect container {} for hostname", container_id);
    }

    auto terminate_handler = this->ev_bus->register_handler<immer::box<events::StopStreamEvent>>(
        [session_id, container_id, this](const immer::box<events::StopStreamEvent> &terminate_ev) {
          if (std::to_string(terminate_ev->session_id) == session_id) {
            docker_api.stop_by_id(container_id);
          }
        });

    auto terminate_lobby_handler = this->ev_bus->register_handler<immer::box<events::StopLobbyEvent>>(
        [session_id, container_id, this](const immer::box<events::StopLobbyEvent> &terminate_ev) {
          if (terminate_ev->lobby_id == session_id) {
            docker_api.stop_by_id(container_id);
          }
        });

    auto unplug_device_handler = this->ev_bus->register_handler<immer::box<events::UnplugDeviceEvent>>(
        [session_id, container_id, hw_db_path, this](const immer::box<events::UnplugDeviceEvent> &ev) {
          if (ev->session_id == session_id) {
            logs::log(logs::debug, "[DOCKER] Received UnplugDeviceEvent for session: {}", ev->session_id);
            for (const auto &[filename, content] : ev->udev_hw_db_entries) {
              try {
                std::filesystem::remove(hw_db_path / filename);
              } catch (const std::filesystem::filesystem_error &e) {
                logs::log(logs::warning, "[DOCKER] Failed to remove udev hwdb entry: {}", e.what());
              }
            }

            for (auto udev_ev : ev->udev_events) {
              udev_ev["ACTION"] = "remove";
              std::string cmd;
              if (udev_ev.count("DEVNAME") == 0) {
                cmd = fake_udev_command(udev_ev);
              } else {
                cmd = fmt::format("{} && rm {}", fake_udev_command(udev_ev), udev_ev["DEVNAME"]);
              }
              logs::log(logs::debug, "[DOCKER] Executing command: {}", cmd);
              docker_api.exec(container_id, {"/bin/bash", "-c", cmd}, "root");
            }
          }
        });

    do {
      // Plug all devices that are waiting in the queue
      while (auto device_ev = plugged_devices_queue->pop(50ms)) {
        if (device_ev->get().session_id == session_id) {
          logs::log(logs::debug, "[DOCKER] Plugging device from queue in session: {}", session_id);
          if (use_fake_udev) {
            create_udev_hw_files(hw_db_path, device_ev->get().udev_hw_db_entries);
          }

          for (auto udev_ev : hidraw_events_first(device_ev->get().udev_events)) {
            std::string cmd;
            if (udev_ev.count("DEVNAME") == 0) {
              cmd = fake_udev_command(udev_ev);
            } else {
              cmd = fmt::format("mkdir -p /dev/input && mknod {} c {} {} && chmod 777 {} && {}",
                                udev_ev["DEVNAME"],
                                udev_ev["MAJOR"],
                                udev_ev["MINOR"],
                                udev_ev["DEVNAME"],
                                fake_udev_command(udev_ev));
            }
            logs::log(logs::debug, "[DOCKER] Executing command: {}", cmd);
            docker_api.exec(container_id, {"/bin/bash", "-c", cmd}, "root", true);
          }
        }
      }

      std::this_thread::sleep_for(500ms);

      // value_or() avoids dereferencing nullopt when the container was removed mid-session.
    } while (docker_api.get_by_id(container_id).value_or(Container{.status = EXITED}).status == RUNNING);

    logs::log(logs::debug, "[DOCKER] Container logs: \n{}", docker_api.get_logs(container_id));
    logs::log(logs::debug, "[DOCKER] Stopping container: {}", docker_container->name);

    this->ev_bus->fire_event(immer::box<events::DockerContainerStopped>{events::DockerContainerStopped{
        .container_id = container_id,
        .hostname = inspected_hostname,
        .session_id = std::string(session_id),
    }});

    if (const auto env = utils::get_env("WOLF_STOP_CONTAINER_ON_EXIT")) {
      if (std::string(env) == "TRUE") {
        docker_api.stop_by_id(container_id);
        docker_api.remove_by_id(container_id);
      }
    }

    logs::log(logs::info, "Stopped container: {}", docker_container->name);
    try {
      std::filesystem::remove_all(udev_base_path);
    } catch (const std::filesystem::filesystem_error &e) {
      logs::log(logs::warning, "Failed to remove udev base path: {}", e.what());
    }
  }
}

} // namespace wolf::core::docker
