#include <crypto/src/sign.hpp>

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_container_properties.hpp>
#include <catch2/matchers/catch_matchers_contains.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <catch2/matchers/catch_matchers_vector.hpp>
#include <rest/endpoints.hpp>

using Catch::Matchers::Equals;

#include <atomic>
#include <crypto/crypto.hpp>
#include <filesystem>
#include <fstream>
#include <moonlight/protocol.hpp>
#include <openssl/x509.h>
#include <optional>
#include <range/v3/view.hpp>
#include <rest/helpers.hpp>
#include <rfl/toml.hpp>
#include <state/config.hpp>
#include <streaming/streaming.hpp>
#include <system_error>
#include <thread>

using namespace moonlight;
using namespace state;
using namespace ranges;

TEST_CASE("LocalState load TOML", "[LocalState]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>();
  auto state = state::load_or_default("config.test.toml", event_bus, running_sessions);
  REQUIRE(state.hostname == "Wolf");
  REQUIRE(state.uuid == "0000-1111-2222-3333");
  REQUIRE(state.support_hevc);

  SECTION("Apps") {
    auto moonlight_profile = state::get_moonlight_profile(state);
    REQUIRE(moonlight_profile);
    immer::vector<immer::box<events::App>> apps = moonlight_profile.value()->apps->load();
    REQUIRE_THAT(apps, Catch::Matchers::SizeIs(2));

    auto first_app = apps.at(0);
    REQUIRE_THAT(first_app->base.title, Equals("Firefox"));
    REQUIRE_THAT(first_app->base.id, Equals("304556286"));
    REQUIRE_THAT(first_app->base.icon_png_path.value(), Equals("firefox.png"));
    auto default_video_source = "interpipesrc name=interpipesrc_{}_video";
    REQUIRE_THAT(first_app->h264_gst_pipeline,
                 Equals(fmt::format("{} !\ndefault !\nh264_pipeline !\nvideo_sink", default_video_source)));
    REQUIRE_THAT(first_app->hevc_gst_pipeline,
                 Equals(fmt::format("{} !\ndefault !\nhevc_pipeline !\nvideo_sink", default_video_source)));
    REQUIRE_THAT(first_app->av1_gst_pipeline,
                 Equals(fmt::format("{} !\nparams !\nav1_pipeline !\nvideo_sink", default_video_source)));
    REQUIRE(first_app->start_virtual_compositor);
    REQUIRE(first_app->render_node == "/dev/dri/renderD128");
    auto first_app_runner = rfl::get<AppDocker>(first_app->runner->serialize().variant());
    REQUIRE_THAT(first_app_runner.image, Equals("ghcr.io/games-on-whales/firefox:master"));

    auto second_app = apps.at(1);
    REQUIRE_THAT(second_app->base.title, Equals("Test ball"));
    REQUIRE_THAT(second_app->base.id, Equals("378473508"));
    REQUIRE(second_app->base.icon_png_path.has_value() == false);
    REQUIRE_THAT(second_app->h264_gst_pipeline,
                 Equals("override DEFAULT SOURCE !\ndefault !\nh264_pipeline !\nvideo_sink"));
    REQUIRE_THAT(second_app->hevc_gst_pipeline,
                 Equals("override DEFAULT SOURCE !\ndefault !\nhevc_pipeline !\nvideo_sink"));
    REQUIRE_THAT(second_app->av1_gst_pipeline,
                 Equals("override DEFAULT SOURCE !\nparams !\nav1_pipeline !\nvideo_sink"));
    REQUIRE(!second_app->start_virtual_compositor);
    REQUIRE(second_app->render_node == "/tmp/dead_beef");
    auto second_app_runner = rfl::get<AppCMD>(second_app->runner->serialize().variant());
    REQUIRE_THAT(second_app_runner.run_cmd, Equals("destroy_computer_now"));
  }

  SECTION("Paired Clients") {
    REQUIRE_THAT(state.paired_clients->load().get(), Catch::Matchers::SizeIs(1));
    REQUIRE_THAT(state.paired_clients->load().get()[0]->client_cert, Equals("A VERY VALID CERTIFICATE"));
    REQUIRE(state.paired_clients->load().get()[0]->settings.run_uid == 1234);
    REQUIRE(state.paired_clients->load().get()[0]->settings.run_gid == 5678);
    REQUIRE(state.paired_clients->load().get()[0]->settings.controllers_override[0] ==
            wolf::config::ControllerType::PS);
    REQUIRE(state.paired_clients->load().get()[0]->settings.mouse_acceleration == 2.5f);
    REQUIRE(state.paired_clients->load().get()[0]->settings.v_scroll_acceleration == 1.5f);
    REQUIRE(state.paired_clients->load().get()[0]->settings.h_scroll_acceleration == 10.2f);
    REQUIRE_THAT(state.paired_clients->load().get()[0]->app_state_folder, Equals("some/folder"));
  }
}

TEST_CASE("Vulkan software bridge for non-compositor apps", "[LocalState]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>();
  auto state = state::load_or_default("config.vulkan.test.toml", event_bus, running_sessions);

  auto moonlight_profile = state::get_moonlight_profile(state);
  REQUIRE(moonlight_profile);
  immer::vector<immer::box<events::App>> apps = moonlight_profile.value()->apps->load();
  REQUIRE_THAT(apps, Catch::Matchers::SizeIs(2));

  auto compositor_app = apps.at(0); // Firefox: default source, runs the compositor
  // Without a GPU the vendor is unknown, zero copy is disabled and the fake
  // Vulkan entry is filtered out: nothing to test here.
  if (compositor_app->h264_gst_pipeline.find("vulkan_h264_pipeline") == std::string::npos) {
    SKIP("no GPU detected: the Vulkan encoder is filtered out without zero copy");
  }

  // Compositor apps keep the bare Vulkan zero-copy params
  REQUIRE_THAT(compositor_app->h264_gst_pipeline,
               Equals(fmt::format("{} !\nvulkan_zero_copy !\nvulkan_h264_pipeline !\nvideo_sink",
                                  "interpipesrc name=interpipesrc_{}_video")));

  // The non-compositor app gets the software bridge instead of the bare caps.
  // Plain concatenation: fmt::format does not process braces in arguments.
  auto software_app = apps.at(1); // Test ball: custom source, no compositor
  auto expected_software_pipeline = std::string("override DEFAULT SOURCE !\n") +
                                    "videoconvertscale !\nvulkanupload !\n"
                                    "video/x-raw(memory:VulkanImage), format=NV12, width={width}, "
                                    "height={height}, pixel-aspect-ratio=1/1" +
                                    " !\nvulkan_h264_pipeline !\nvideo_sink";
  REQUIRE_THAT(software_app->h264_gst_pipeline, Equals(expected_software_pipeline));

  // Family consistency: the fake software HEVC/AV1 encoders cannot consume
  // Vulkan images and are disabled when the H264 encoder is Vulkan
  REQUIRE(software_app->hevc_gst_pipeline.empty());
  REQUIRE(software_app->av1_gst_pipeline.empty());
}

TEST_CASE("LocalState pairing information", "[LocalState]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto clients_atom = std::make_shared<immer::atom<state::PairedClientList>>();
  auto cfg = state::Config{.config_source = "config.test.toml", .paired_clients = clients_atom};
  auto a_client_cert = "-----BEGIN CERTIFICATE-----\n"
                       "MIICvzCCAaegAwIBAgIBADANBgkqhkiG9w0BAQsFADAjMSEwHwYDVQQDDBhOVklE\n"
                       "SUEgR2FtZVN0cmVhbSBDbGllbnQwHhcNMjEwNzEwMDgzNjE3WhcNNDEwNzA1MDgz\n"
                       "NjE3WjAjMSEwHwYDVQQDDBhOVklESUEgR2FtZVN0cmVhbSBDbGllbnQwggEiMA0G\n"
                       "CSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQC1c49oJxPkIGjUNSwEpNuvNZB/hRoe\n"
                       "DZPMe3gZ1abOSJFyK3VbQNSOVK6qEfBrHqQgNVMtXZVS5XDfDRW9E37QcAl5Apex\n"
                       "/NAG2fNHYAvO6P6Gj+/m0XBWcVREzjGCdKJI+9ToNeB6dQtKw26LvlIbHfprBZ+1\n"
                       "QPr3DuUuTCIdxacJrSoUyqakswGr82j3+Dt3dU0LWCquVeeOMhMVN+EFzjFbDJbz\n"
                       "+sNLTM2E7HeKNeIr/0oFhyA2b5Kb4vd+z1GfW38o85gDU8ni6FOmEaFTi3TdZ1yR\n"
                       "RxdKKd9k+myCNHLiyBA9K4Q2JYuUkYxZzsZrKVH7LWfH79qaMvj87iEnAgMBAAEw\n"
                       "DQYJKoZIhvcNAQELBQADggEBADVm005jqiFEGuH6JfTKRcZU3PMmFrEmJTmvPiyh\n"
                       "a4b75jai0hLRCzNDu6bSzlXH346YK/x7AVkSZIoD2hTpujVlHIHLoSJzkrmMxIFR\n"
                       "sZRjh0EGaAmvDuEXADUE0MGpoWLUQumiDWwuSbEzPyr7BID68A3Q6jKwd65D2+ut\n"
                       "snLzlErTl5fgHkLWV6plelcMgPSo4T+E7APm4LHlP5uxiixAfnhDlzuAeD5r1rsD\n"
                       "UkrNfMfXnRzPSwXiNYHZ+UoQuchoMCSAa+kcsQ+zsdPwAJ3stwQGcfpvYhdZv1a1\n"
                       "oPJpyCigkmv0uH4CeJ09A/6Da2uY+HIwVq85qteMVSUTtV0=\n"
                       "-----END CERTIFICATE-----\n";

  SECTION("Checking pairing mechanism") {
    REQUIRE(state::get_client_via_ssl(cfg, a_client_cert).has_value() == false);
    state::pair(cfg, {a_client_cert});
    REQUIRE(state::get_client_via_ssl(cfg, a_client_cert).has_value() == true);

    auto another_cert = "-----BEGIN CERTIFICATE-----\n"
                        "MIIC6zCCAdOgAwIBAgIBATANBgkqhkiG9w0BAQsFADA5MQswCQYDVQQGEwJJVDEW\n"
                        "MBQGA1UECgwNR2FtZXNPbldoYWxlczESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTIy\n"
                        "MDgzMTA1NDIzM1oXDTQyMDgyNjA1NDIzM1owOTELMAkGA1UEBhMCSVQxFjAUBgNV\n"
                        "BAoMDUdhbWVzT25XaGFsZXMxEjAQBgNVBAMMCWxvY2FsaG9zdDCCASIwDQYJKoZI\n"
                        "hvcNAQEBBQADggEPADCCAQoCggEBAKYAuR+nnhekgyOvEKPhNdGiGECe5iiPo/4g\n"
                        "yzrXEIKggr1oTauqmBPUhVT6sGuuKE5cR0u4pHm7bcUZAeBdssPzq8IJBKRzEgeM\n"
                        "AtoWu+MsWijbq2wSKJTLe9e0/WClk0iFopvVrhyai2hbxqlWxyTyxWVxKg4iECAg\n"
                        "7TT9EAAuZzS5EhfOBA6+xREdDse5TzkTLWHVSNIaDgPuJiM3DXHjt64C0ubTNklO\n"
                        "VDzU5nBYwOidi64EsznpnHT7Zhj0fhB8g7rV6n4ZEi65o6vhAbC6J4IBCBXLw9R/\n"
                        "s8cglKED3ebS9gGE9V+0exXkCr+X6JqQ8tnuJaWoeXIWTctatB0CAwEAATANBgkq\n"
                        "hkiG9w0BAQsFAAOCAQEAnQ5+pnjzAylkoA/vi6DxxwlCxWsDS6HlPptlpY+AlY6q\n"
                        "PvQMHxrRMGXYWl+70ja8GvvlfZLf0zj/wc8vjxFB/+P3mOLv00YBGdryIF5Fijg9\n"
                        "h9LZ9+raPvR/xIDevubveQgX/Kcl2cX59/aaIwKPUJH4BHzRTJ2W32B8Fw1KO/sp\n"
                        "CH7xDcplhPQ6YvTedFBBu1AcSiRpmGcOuo1+HMJZLj3ek7NrFOSjfptIStleYixj\n"
                        "Gxy5pgOEuXuSoi3dJInrwc3dBILZBDYyBg7jPBDjRC+ld24q6/TYHBPKbmaM2iFa\n"
                        "AXQMq/fmtPxEDHY0NguWUhGt3uooTiakv1u9zex/Cg==\n"
                        "-----END CERTIFICATE-----";

    REQUIRE(state::get_client_via_ssl(cfg, another_cert).has_value() == false);
    state::pair(cfg, {another_cert});
    REQUIRE(state::get_client_via_ssl(cfg, another_cert).has_value() == true);
    REQUIRE_THAT(cfg.paired_clients->load().get(), Catch::Matchers::SizeIs(2));

    state::unpair(cfg, {a_client_cert});
    REQUIRE(state::get_client_via_ssl(cfg, a_client_cert).has_value() == false);
    REQUIRE(state::get_client_via_ssl(cfg, another_cert).has_value() == true);
    REQUIRE_THAT(cfg.paired_clients->load().get(), Catch::Matchers::SizeIs(1));

    state::unpair(cfg, {another_cert});
    REQUIRE_THAT(cfg.paired_clients->load().get(), Catch::Matchers::SizeIs(0));
  }
}

static std::string read_file(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

TEST_CASE("LocalState config is saved atomically", "[LocalState]") {
  namespace fs = std::filesystem;
  auto test_dir = fs::temp_directory_path() / ("wolf-config-" + state::gen_uuid());
  fs::create_directories(test_dir);
  auto config_file = test_dir / "config.toml";
  fs::copy_file("config.test.toml", config_file);

  auto event_bus = std::make_shared<events::EventBusType>();
  auto running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>();
  auto cfg = state::load_or_default(config_file.string(), event_bus, running_sessions);

  auto profiles = cfg.profiles->load().get();
  REQUIRE(!profiles.empty());
  auto renamed_profile = events::Profile{.id = profiles[0]->id,
                                         .name = "Renamed profile",
                                         .icon_png_path = profiles[0]->icon_png_path,
                                         .pin = profiles[0]->pin,
                                         .apps = profiles[0]->apps};
  auto updated_profiles = profiles.set(0, immer::box<events::Profile>{renamed_profile});

  SECTION("Content is saved and no temporary file is left behind") {
    state::update_profiles(cfg, updated_profiles);

    auto saved = rfl::toml::load<wolf::config::WolfConfig, rfl::DefaultIfMissing>(config_file.string()).value();
    REQUIRE(saved.uuid == "0000-1111-2222-3333");
    REQUIRE(saved.profiles[0].name == "Renamed profile");
    REQUIRE(saved.profiles.size() == profiles.size());

    // No temporary file left behind
    auto files = std::vector<std::string>{};
    for (const auto &entry : fs::directory_iterator(test_dir)) {
      files.push_back(entry.path().filename().string());
    }
    std::sort(files.begin(), files.end());
    REQUIRE_THAT(files, Equals(std::vector<std::string>{"config.toml"}));
  }

  SECTION("Permissions are preserved") {
    fs::permissions(config_file, fs::perms::owner_read | fs::perms::owner_write);
    state::update_profiles(cfg, updated_profiles);
    REQUIRE(fs::status(config_file).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
  }

  SECTION("A failed save leaves memory unchanged") {
    fs::remove_all(test_dir);
    REQUIRE_THROWS(state::update_profiles(cfg, updated_profiles));
    REQUIRE(cfg.profiles->load()->at(0)->name == profiles[0]->name);
  }

  SECTION("Readers never see a partially written file") {
    state::update_profiles(cfg, updated_profiles);
    const auto expected_content = read_file(config_file);
    REQUIRE(!expected_content.empty());

    std::atomic_bool writer_done = false;
    std::atomic_int reads = 0;
    std::atomic_int bad_reads = 0;
    std::thread reader([&]() {
      while (!writer_done) {
        if (read_file(config_file) != expected_content) {
          bad_reads++;
        }
        reads++;
      }
    });
    for (int i = 0; i < 100; i++) {
      state::update_profiles(cfg, updated_profiles);
    }
    writer_done = true;
    reader.join();

    REQUIRE(reads > 0);
    REQUIRE(bad_reads == 0);
  }

  SECTION("Concurrent updates to different parts of the config are not lost") {
    auto clients = cfg.paired_clients->load().get();
    REQUIRE(!clients.empty());
    auto client_id = state::get_client_id(clients[0]);
    auto updated_client = state::PairedClient{.client_cert = clients[0]->client_cert,
                                              .app_state_folder = "updated-state-folder",
                                              .settings = clients[0]->settings};

    auto other_cfg = cfg; // Copies of Config must share the same lock
    std::thread clients_writer([&]() {
      for (int i = 0; i < 30; i++) {
        state::update_client_settings(cfg, client_id, updated_client);
      }
    });
    std::thread profiles_writer([&]() {
      for (int i = 0; i < 30; i++) {
        state::update_profiles(other_cfg, updated_profiles);
      }
    });
    clients_writer.join();
    profiles_writer.join();

    auto saved = rfl::toml::load<wolf::config::WolfConfig, rfl::DefaultIfMissing>(config_file.string()).value();
    REQUIRE(saved.paired_clients[0].app_state_folder == "updated-state-folder");
    REQUIRE(saved.profiles[0].name == "Renamed profile");
  }

  SECTION("Concurrent updates to the same section are not lost") {
    auto clients = cfg.paired_clients->load().get();
    REQUIRE(!clients.empty());
    auto client_id = state::get_client_id(clients[0]);

    constexpr int profile_threads_count = 4;
    constexpr int updates_per_thread = 10;

    std::vector<std::thread> profile_writers;
    for (int t = 0; t < profile_threads_count; t++) {
      profile_writers.emplace_back([&cfg, t]() {
        for (int i = 0; i < updates_per_thread; i++) {
          state::update_profiles(cfg, [t, i](const state::ProfilesList &ps) {
            auto new_profile = events::Profile{
                .id = fmt::format("t{}-{}", t, i),
                .name = fmt::format("Thread {} update {}", t, i),
                .icon_png_path = "",
                .pin = std::nullopt,
                .apps = std::make_shared<immer::atom<immer::vector<immer::box<events::App>>>>()};
            return ps.push_back(immer::box<events::Profile>{new_profile});
          });
        }
      });
    }

    std::thread uid_writer([&]() {
      for (int i = 0; i < updates_per_thread; i++) {
        state::update_client_settings(cfg, client_id, [](const state::PairedClient &current_client) {
          auto updated = current_client;
          updated.settings.run_uid = 1234;
          return updated;
        });
      }
    });
    std::thread gid_writer([&]() {
      for (int i = 0; i < updates_per_thread; i++) {
        state::update_client_settings(cfg, client_id, [](const state::PairedClient &current_client) {
          auto updated = current_client;
          updated.settings.run_gid = 4321;
          return updated;
        });
      }
    });

    for (auto &writer : profile_writers) {
      writer.join();
    }
    uid_writer.join();
    gid_writer.join();

    const auto expected_profiles = profiles.size() + profile_threads_count * updates_per_thread;
    REQUIRE(cfg.profiles->load()->size() == expected_profiles);

    auto saved = rfl::toml::load<wolf::config::WolfConfig, rfl::DefaultIfMissing>(config_file.string()).value();
    REQUIRE(saved.profiles.size() == expected_profiles);

    auto saved_client = std::find_if(saved.paired_clients.begin(), saved.paired_clients.end(), [&](const auto &client) {
      return client.client_cert == clients[0]->client_cert;
    });
    REQUIRE(saved_client != saved.paired_clients.end());
    REQUIRE(saved_client->settings.run_uid == 1234);
    REQUIRE(saved_client->settings.run_gid == 4321);

    auto in_memory_client = state::get_client_by_id(cfg, std::to_string(client_id));
    REQUIRE(in_memory_client.has_value());
    REQUIRE(in_memory_client->settings.run_uid == 1234);
    REQUIRE(in_memory_client->settings.run_gid == 4321);
  }

  SECTION("update_client_settings reports a missing client") {
    const auto original_content = read_file(config_file);
    auto missing_id = std::hash<std::string>{}("a client that is not paired");

    auto found = state::update_client_settings(cfg, missing_id, [](const state::PairedClient &current_client) {
      auto updated = current_client;
      updated.settings.run_uid = 1234;
      return updated;
    });

    REQUIRE_FALSE(found);
    REQUIRE(read_file(config_file) == original_content);
  }

  SECTION("A failed save leaves file and memory untouched") {
    // A directory can't be opened by ofstream, even as root
    fs::create_directory(test_dir / "config.toml.tmp");
    const auto original_content = read_file(config_file);

    REQUIRE_THROWS(state::update_profiles(cfg, updated_profiles));
    REQUIRE(read_file(config_file) == original_content);
    REQUIRE(cfg.profiles->load()->at(0)->name == profiles[0]->name);

    fs::remove(test_dir / "config.toml.tmp");
  }

  fs::remove_all(test_dir);
}

TEST_CASE("LocalState config fallback when rename is unavailable", "[LocalState]") {
  namespace fs = std::filesystem;
  auto test_dir = fs::temp_directory_path() / ("wolf-config-fallback-" + state::gen_uuid());
  fs::create_directories(test_dir);
  auto config_file = test_dir / "config.toml";
  const auto tmp_file = fs::path(config_file.string() + ".tmp");
  const std::string original_content = "original config\n";
  const std::string new_content = "updated config with more content\n";
  {
    std::ofstream out(config_file, std::ios::binary | std::ios::trunc);
    out << original_content;
  }

  SECTION("EBUSY falls back to writing in place") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [](const std::string &, const std::string &) {
      return std::make_error_code(std::errc::device_or_resource_busy);
    };

    state::detail::save_file_atomically(config_file.string(), new_content, ops);

    REQUIRE(read_file(config_file) == new_content);
    REQUIRE_FALSE(fs::exists(tmp_file));
  }

  SECTION("EXDEV falls back to writing in place") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [](const std::string &, const std::string &) {
      return std::make_error_code(std::errc::cross_device_link);
    };

    state::detail::save_file_atomically(config_file.string(), new_content, ops);

    REQUIRE(read_file(config_file) == new_content);
    REQUIRE_FALSE(fs::exists(tmp_file));
  }

  SECTION("An unreadable source is left untouched") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [](const std::string &, const std::string &) {
      return std::make_error_code(std::errc::device_or_resource_busy);
    };
    ops.read_file = [](const std::string &) -> std::optional<std::string> { return std::nullopt; };
    int write_calls = 0;
    ops.write_in_place = [&write_calls](const std::string &, std::string_view) {
      write_calls++;
      return true;
    };

    REQUIRE_THROWS(state::detail::save_file_atomically(config_file.string(), new_content, ops));
    REQUIRE(write_calls == 0);
    REQUIRE(read_file(config_file) == original_content);
    REQUIRE(read_file(tmp_file) == new_content);
  }

  SECTION("A source that vanishes before the fallback is not recreated") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [&config_file](const std::string &, const std::string &) {
      std::error_code remove_ec;
      fs::remove(config_file, remove_ec);
      return std::make_error_code(std::errc::device_or_resource_busy);
    };

    REQUIRE_THROWS(state::detail::save_file_atomically(config_file.string(), new_content, ops));
    REQUIRE_FALSE(fs::exists(config_file));
    REQUIRE(read_file(tmp_file) == new_content);
  }

  SECTION("A partial in-place write restores the previous content") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [](const std::string &, const std::string &) {
      return std::make_error_code(std::errc::device_or_resource_busy);
    };
    int write_calls = 0;
    ops.write_in_place = [&write_calls](const std::string &file, std::string_view content) {
      write_calls++;
      std::ofstream out(file, std::ios::binary | std::ios::trunc);
      auto written = write_calls == 1 ? content.substr(0, 3) : content;
      out.write(written.data(), static_cast<std::streamsize>(written.size()));
      out.close();
      return write_calls > 1;
    };

    REQUIRE_THROWS(state::detail::save_file_atomically(config_file.string(), new_content, ops));
    REQUIRE(write_calls == 2);
    REQUIRE(read_file(config_file) == original_content);
    REQUIRE(read_file(tmp_file) == new_content);
  }

  SECTION("A failed restoration keeps the new content in the temporary file") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [](const std::string &, const std::string &) {
      return std::make_error_code(std::errc::cross_device_link);
    };
    int write_calls = 0;
    ops.write_in_place = [&write_calls](const std::string &file, std::string_view) {
      write_calls++;
      std::ofstream out(file, std::ios::binary | std::ios::trunc);
      out << "partial";
      out.close();
      return false;
    };

    REQUIRE_THROWS(state::detail::save_file_atomically(config_file.string(), new_content, ops));
    REQUIRE(write_calls == 2);
    REQUIRE(read_file(tmp_file) == new_content);
  }

  SECTION("Other rename errors do not fall back to writing in place") {
    auto ops = state::detail::real_atomic_save_ops();
    ops.rename_file = [](const std::string &, const std::string &) {
      return std::make_error_code(std::errc::permission_denied);
    };
    int write_calls = 0;
    ops.write_in_place = [&write_calls](const std::string &, std::string_view) {
      write_calls++;
      return true;
    };

    REQUIRE_THROWS(state::detail::save_file_atomically(config_file.string(), new_content, ops));
    REQUIRE(write_calls == 0);
    REQUIRE(read_file(config_file) == original_content);
    REQUIRE_FALSE(fs::exists(tmp_file));
  }

  fs::remove_all(test_dir);
}

/**
 * A cert that names an issuer Wolf doesn't have, signed by a key of the client's choosing: it proves nothing.
 */
static x509::x509_ptr cert_with_unknown_issuer() {
  auto pkey = x509::generate_key();
  auto cert = x509::x509_ptr(X509_new(), X509_free);
  ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
  X509_set_version(cert.get(), 2);
  X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
  X509_gmtime_adj(X509_get_notAfter(cert.get()), 3600);
  X509_set_pubkey(cert.get(), pkey.get());
  auto subject = X509_NAME_new();
  X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, (unsigned char *)"client", -1, -1, 0);
  X509_set_subject_name(cert.get(), subject);
  X509_NAME_free(subject);
  auto issuer = X509_NAME_new();
  X509_NAME_add_entry_by_txt(issuer, "CN", MBSTRING_ASC, (unsigned char *)"Unknown CA", -1, -1, 0);
  X509_set_issuer_name(cert.get(), issuer);
  X509_NAME_free(issuer);
  X509_sign(cert.get(), pkey.get(), EVP_sha256());
  return cert;
}

TEST_CASE("Client certs naming an unknown issuer aren't paired", "[LocalState]") {
  auto paired = x509::generate_x509(x509::generate_key());

  SECTION("The paired cert itself passes") {
    REQUIRE_FALSE(x509::verification_error(paired, paired).has_value());
  }

  SECTION("Another self-signed cert is refused") {
    auto other = x509::generate_x509(x509::generate_key());
    REQUIRE(x509::verification_error(paired, other).has_value());
  }

  SECTION("A cert naming an unknown issuer is refused by default") {
    auto forged = cert_with_unknown_issuer();
    auto error = x509::verification_error(paired, forged);
    REQUIRE(error.has_value());
    REQUIRE_THAT(error.value(), Equals("unable to get local issuer certificate"));
  }

  SECTION("...and accepted only with the moonlight-embedded workaround on") {
    REQUIRE_FALSE(x509::verification_error(paired, cert_with_unknown_issuer(), true).has_value());
  }

  SECTION("...also through the HTTPS servers' paired-client lookup") {
    auto clients = std::make_shared<immer::atom<state::PairedClientList>>();
    clients->update(
        [&paired](auto list) { return list.push_back(PairedClient{.client_cert = x509::get_cert_pem(paired)}); });
    auto cfg = state::Config{.config_source = "config.test.toml", .paired_clients = clients};
    REQUIRE(state::get_client_via_ssl(cfg, paired).has_value());
    REQUIRE_FALSE(state::get_client_via_ssl(cfg, cert_with_unknown_issuer()).has_value());
  }
}

TEST_CASE("Mocked serverinfo", "[MoonlightProtocol]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>();
  auto cfg = state::load_or_default("config.test.toml", event_bus, running_sessions);
  immer::array<DisplayMode> displayModes = {{1920, 1080, 60}, {1024, 768, 30}};

  SECTION("server_info conforms with the expected HEVC response") {
    auto result = serverinfo(false,
                             0,
                             0,
                             1,
                             cfg.uuid,
                             cfg.hostname,
                             "AA:BB:CC:DD",
                             "192.168.99.1",
                             displayModes,
                             false,
                             true,
                             false);

    REQUIRE(xml_to_str(result) ==
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<root status_code=\"200\">"
            "<hostname>Wolf</hostname>"
            "<appversion>7.1.431.-1</appversion>"
            "<GfeVersion>3.23.0.74</GfeVersion>"
            "<uniqueid>0000-1111-2222-3333</uniqueid>"
            "<MaxLumaPixelsHEVC>1869449984</MaxLumaPixelsHEVC>"
            "<ServerCodecModeSupport>257</ServerCodecModeSupport>"
            "<HttpsPort>0</HttpsPort>"
            "<ExternalPort>1</ExternalPort>"
            "<mac>AA:BB:CC:DD</mac>"
            "<LocalIP>192.168.99.1</LocalIP>"
            "<SupportedDisplayMode>"
            "<DisplayMode><Width>1920</Width><Height>1080</Height><RefreshRate>60</RefreshRate></DisplayMode>"
            "<DisplayMode><Width>1024</Width><Height>768</Height><RefreshRate>30</RefreshRate></DisplayMode>"
            "</SupportedDisplayMode><PairStatus>0</PairStatus>"
            "<currentgame>0</currentgame>"
            "<state>SUNSHINE_SERVER_FREE</state>"
            "</root>");
    REQUIRE(result.get<bool>("root.PairStatus") == false);
  }

  SECTION("server_info conforms with the expected AV1 response") {
    auto result = serverinfo(true,
                             0,
                             0,
                             1,
                             cfg.uuid,
                             cfg.hostname,
                             "AA:BB:CC:DD",
                             "192.168.1.1",
                             displayModes,
                             true,
                             false,
                             true);

    REQUIRE(xml_to_str(result) ==
            "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
            "<root status_code=\"200\">"
            "<hostname>Wolf</hostname>"
            "<appversion>7.1.431.-1</appversion>"
            "<GfeVersion>3.23.0.74</GfeVersion>"
            "<uniqueid>0000-1111-2222-3333</uniqueid>"
            "<MaxLumaPixelsHEVC>0</MaxLumaPixelsHEVC>"
            "<ServerCodecModeSupport>65537</ServerCodecModeSupport>"
            "<HttpsPort>0</HttpsPort>"
            "<ExternalPort>1</ExternalPort>"
            "<mac>AA:BB:CC:DD</mac>"
            "<LocalIP>192.168.1.1</LocalIP>"
            "<SupportedDisplayMode>"
            "<DisplayMode><Width>1920</Width><Height>1080</Height><RefreshRate>60</RefreshRate></DisplayMode>"
            "<DisplayMode><Width>1024</Width><Height>768</Height><RefreshRate>30</RefreshRate></DisplayMode>"
            "</SupportedDisplayMode>"
            "<PairStatus>1</PairStatus>"
            "<currentgame>0</currentgame>"
            "<state>SUNSHINE_SERVER_BUSY</state>"
            "</root>");
    REQUIRE(result.get<bool>("root.PairStatus") == true);
  }
}

// Stuff generated from Moonlight
struct PairingData {
  std::string pin = "7284";
  std::string salt = "a0c288cfb0ea624ec3e5cc54d6ab7e38";
  std::string client_challenge = "60418ac415307d7a1f9695ba04e1ae34";
  std::string server_challenge_resp = "2798e4a56fa102558e8c93b892fbbe17b06b0cac91855ceb536ca2def53f7cf1";
  std::string client_pairing_secret =
      "3dda32b87413e98005d608df9c54323f507ccaef60a5a31acfc2b9bc64bb27e3cc467555bf81bc0464dc4b1488810d435266f31e22acd275"
      "07bce4a8173d1b4c5ea51f47d702a074e9cf95c6ff6cb7cf85e1abf9d236c5e3b638601092adc6a993f77b0585100994cecec88e01023f7f"
      "0ef13e8d66f5ba89608f1838c85d214b91a4be276d9ad555382a599b142b1e62b571427dc30697342da9995bfc5362cc27f09a3cb3622eda"
      "9f6ccad3385e296e5b9b296377523e0e41b5748d60ea96f2ebabb9c30c13e98cef420d87e266f72bfc2e18cf584a03e6141e9dd4967dd77e"
      "4ce99b20f73e37caf801931babbc4ff75df4013b529651b97d7bfc228d2c13785c50e22071bc6ce1332ee777a009c630";
  std::string client_cert_base64 =
      "2d2d2d2d2d424547494e2043455254494649434154452d2d2d2d2d0a4d494943767a43434161656741774942416749424144414e42676b71"
      "686b694739773042415173464144416a4d53457748775944565151444442684f566b6c450a53554567523246745a564e30636d5668625342"
      "4462476c6c626e51774868634e4d6a45774e7a45774d44677a4e6a45335768634e4e4445774e7a41314d44677a0a4e6a4533576a416a4d53"
      "457748775944565151444442684f566b6c4553554567523246745a564e30636d56686253424462476c6c626e5177676745694d4130470a43"
      "53714753496233445145424151554141344942447741776767454b416f4942415143316334396f4a78506b49476a554e537745704e75764e"
      "5a422f68526f650a445a504d6533675a3161624f534a46794b335662514e534f564b367145664272487151674e564d74585a565335584466"
      "445257394533375163416c35417065780a2f4e414732664e485941764f365036476a2b2f6d30584257635652457a6a4743644b4a492b3954"
      "6f4e6542366451744b7732364c766c496248667072425a2b310a5150723344755575544349647861634a72536f557971616b737747723832"
      "6a332b4474336455304c574371755665654f4d684d564e2b45467a6a4662444a627a0a2b734e4c544d32453748654b4e6549722f306f4668"
      "79413262354b623476642b7a3147665733386f3835674455386e6936464f6d45614654693354645a3179520a5278644b4b64396b2b6d7943"
      "4e484c69794241394b3451324a5975556b59785a7a735a724b5648374c576648373971614d766a383769456e41674d42414145770a445159"
      "4a4b6f5a496876634e4151454c42514144676745424144566d3030356a71694645477548364a66544b52635a5533504d6d4672456d4a546d"
      "76506979680a61346237356a616930684c52437a4e44753662537a6c5848333436594b2f783741566b535a496f4432685470756a566c4849"
      "484c6f534a7a6b726d4d784946520a735a526a6830454761416d764475455841445545304d47706f574c5551756d69445777755362457a50"
      "7972374249443638413351366a4b7764363544322b75740a736e4c7a6c4572546c356667486b4c575636706c656c634d6750536f34542b45"
      "3741506d344c486c5035757869697841666e68446c7a754165443572317273440a556b724e664d66586e527a50537758694e59485a2b556f"
      "517563686f4d435341612b6b6373512b7a73645077414a337374775147636670765968645a763161310a6f504a70794369676b6d76307548"
      "3443654a3039412f3644613275592b484977567138357174654d565355547456303d0a2d2d2d2d2d454e442043455254494649434154452d"
      "2d2d2d2d0a";
};

// Stuff generated on our side
struct ServerData {
  std::string server_secret = crypto::hex_to_str("AB7D178785415C893A6757C1B736105A", true);
  x509::x509_ptr server_cert =
      x509::cert_from_string("-----BEGIN CERTIFICATE-----\n"
                             "MIIC6zCCAdOgAwIBAgIBATANBgkqhkiG9w0BAQsFADA5MQswCQYDVQQGEwJJVDEW\n"
                             "MBQGA1UECgwNR2FtZXNPbldoYWxlczESMBAGA1UEAwwJbG9jYWxob3N0MB4XDTIy\n"
                             "MDQwOTA5MTYwNVoXDTQyMDQwNDA5MTYwNVowOTELMAkGA1UEBhMCSVQxFjAUBgNV\n"
                             "BAoMDUdhbWVzT25XaGFsZXMxEjAQBgNVBAMMCWxvY2FsaG9zdDCCASIwDQYJKoZI\n"
                             "hvcNAQEBBQADggEPADCCAQoCggEBAMt482VY3ToUuUy6NbMhfxQgI7tJZ8fkNeVp\n"
                             "9WOnHCL9YKR07oXGLGpE0a7vXAy8lcVsOU1Hx+pfbGj56rXsne4Uqf6p2OY/cvfx\n"
                             "uSrGGgn+cKteR4bIJND4Nq6DrdlhIl5bYyZ/4sBHn+L99Zh9elKVtx/lclA8Ra8Q\n"
                             "2kupa7405TnR0lcgRVilRdHHb7HhlvCQfu1Umb3gv4I5TKIkpA/JaBTZoWzIkbAc\n"
                             "V9499JSl9gepsdlX8guljn1UlqKsHAT31vH+YG8wjtqEGYlNIO4N98lw8OEUXmRl\n"
                             "rRSRA+s++FdxBpJG2Lu/RWicRCPylNKcZiv2S1YqT3bDEPKf1LcCAwEAATANBgkq\n"
                             "hkiG9w0BAQsFAAOCAQEAqPBqzvDjl89pZMll3Ge8RS7HeDuzgocrhOcT2jnk4ag7\n"
                             "/TROZuISjDp6+SnL3gPEt7E2OcFAczTg3l/wbT5PFb6vM96saLm4EP0zmLfK1FnM\n"
                             "JDRahKutP9rx6RO5OHqsUB+b4jA4W0L9UnXUoLKbjig501AUix0p52FBxu+HJ90r\n"
                             "HlLs3Vo6nj4Z/PZXrzaz8dtQ/KJMpd/g/9xlo6BKAnRk5SI8KLhO4hW6zG0QA56j\n"
                             "X4wnh1bwdiidqpcgyuKossLOPxbS786WmsesaAWPnpoY6M8aija+ALwNNuWWmyMg\n"
                             "9SVDV76xJzM36Uq7Kg3QJYTlY04WmPIdJHkCtXWf9g==\n"
                             "-----END CERTIFICATE-----");
  std::string server_pkey = "-----BEGIN PRIVATE KEY-----\n"
                            "MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQDLePNlWN06FLlM\n"
                            "ujWzIX8UICO7SWfH5DXlafVjpxwi/WCkdO6FxixqRNGu71wMvJXFbDlNR8fqX2xo\n"
                            "+eq17J3uFKn+qdjmP3L38bkqxhoJ/nCrXkeGyCTQ+Daug63ZYSJeW2Mmf+LAR5/i\n"
                            "/fWYfXpSlbcf5XJQPEWvENpLqWu+NOU50dJXIEVYpUXRx2+x4ZbwkH7tVJm94L+C\n"
                            "OUyiJKQPyWgU2aFsyJGwHFfePfSUpfYHqbHZV/ILpY59VJairBwE99bx/mBvMI7a\n"
                            "hBmJTSDuDffJcPDhFF5kZa0UkQPrPvhXcQaSRti7v0VonEQj8pTSnGYr9ktWKk92\n"
                            "wxDyn9S3AgMBAAECggEAbEhQ14WELg2rUz7hpxPTaiV0fo4hEcrMN+u8sKzVF3Xa\n"
                            "QYsNCNoe9urq3/r39LtDxU3D7PGfXYYszmz50Jk8ruAGW8WN7XKkv3i/fxjv8JOc\n"
                            "6EYDMKJAnYkKqLLhCQddX/Oof2udg5BacVWPpvhX6a1NSEc2H6cDupfwZEWkVhMi\n"
                            "bCC3JcNmjFa8N7ow1/5VQiYVTjpxfV7GY1GRe7vMvBucdQKH3tUG5PYXKXytXw/j\n"
                            "KDLaECiYVT89KbApkI0zhy7I5g3LRq0Rs5fmYLCjVebbuAL1W5CJHFJeFOgMKvnO\n"
                            "QSl7MfHkTnzTzUqwkwXjgNMGsTosV4UloL9gXVF6GQKBgQD5fI771WETkpaKjWBe\n"
                            "6XUVSS98IOAPbTGpb8CIhSjzCuztNAJ+0ey1zklQHonMFbdmcWTkTJoF3ECqAos9\n"
                            "vxB4ROg+TdqGDcRrXa7Twtmhv66QvYxttkaK3CqoLX8CCTnjgXBCijo6sCpo6H1T\n"
                            "+y55bBDpxZjNFT5BV3+YPBfWQwKBgQDQyNt+saTqJqxGYV7zWQtOqKORRHAjaJpy\n"
                            "m5035pky5wORsaxQY8HxbsTIQp9jBSw3SQHLHN/NAXDl2k7VAw/axMc+lj9eW+3z\n"
                            "2Hv5LVgj37jnJYEpYwehvtR0B4jZnXLyLwShoBdRPkGlC5fs9+oWjQZoDwMLZfTg\n"
                            "eZVOJm6SfQKBgQDfxYcB/kuKIKsCLvhHaSJpKzF6JoqRi6FFlkScrsMh66TCxSmP\n"
                            "0n58O0Cqqhlyge/z5LVXyBVGOF2Pn6SAh4UgOr4MVAwyvNp2aprKuTQ2zhSnIjx4\n"
                            "k0sGdZ+VJOmMS/YuRwUHya+cwDHp0s3Gq77tja5F38PD/s/OD8sUIqJGvQKBgBfI\n"
                            "6ghy4GC0ayfRa+m5GSqq14dzDntaLU4lIDIAGS/NVYDBhunZk3yXq99Mh6/WJQVf\n"
                            "Uc77yRsnsN7ekeB+as33YONmZm2vd1oyLV1jpwjfMcdTZHV8jKAGh1l4ikSQRUoF\n"
                            "xTdMb5uXxg6xVWtvisFq63HrU+N2iAESmMnAYxRZAoGAVEFJRRjPrSIUTCCKRiTE\n"
                            "br+cHqy6S5iYRxGl9riKySBKeU16fqUACIvUqmqlx4Secj3/Hn/VzYEzkxcSPwGi\n"
                            "qMgdS0R+tacca7NopUYaaluneKYdS++DNlT/m+KVHqLynQr54z1qBlThg9KGrpmM\n"
                            "LGZkXtQpx6sX7v3Kq56PkNk=\n"
                            "-----END PRIVATE KEY-----";
};

TEST_CASE("Pairing moonlight", "[MoonlightProtocol]") {
  PairingData moonlight_data;
  ServerData server_data;

  // PHASE 1
  auto server_cert_pem = x509::get_cert_pem(server_data.server_cert);
  auto [xml_p1, aes_key] = moonlight::pair::get_server_cert(moonlight_data.pin, moonlight_data.salt, server_cert_pem);
  REQUIRE(crypto::str_to_hex(aes_key) == "8A0191F59F31950D5DE3396901AA585D");

  // PHASE 2
  auto server_cert_sig = x509::get_cert_signature(server_data.server_cert);
  auto [xml_p2, server_secret_pair] = moonlight::pair::send_server_challenge(aes_key,
                                                                             moonlight_data.client_challenge,
                                                                             server_cert_sig,
                                                                             server_data.server_secret,
                                                                             server_data.server_secret);
  auto [server_secret_ret, server_challenge_ret] = server_secret_pair;
  REQUIRE(server_data.server_secret == server_secret_ret);
  REQUIRE(server_data.server_secret == server_challenge_ret);
  REQUIRE(xml_p2.get<std::string>("root.challengeresponse") ==
          "2A86F54B35997EAE9CC30D3F06E66D93178FB7892180FEE2B4BBB8C68473BDE13401EFE6604815200DE9BEA7D2215FC4");

  // PHASE 3
  auto [xml_p3, client_hash] = moonlight::pair::get_client_hash(aes_key,
                                                                server_data.server_secret,
                                                                moonlight_data.server_challenge_resp,
                                                                server_data.server_pkey);
  REQUIRE(crypto::str_to_hex(client_hash) == "3875FFF759355205355EFE5D3065CD776A06A806CAAE0CEFAEF22475D593CEA4");
  auto pairing_secret = xml_p3.get<std::string>("root.pairingsecret");
  REQUIRE(
      pairing_secret ==
      "AB7D178785415C893A6757C1B736105A9D9B953D2D5DE21B5CA8483FFF677223A2C5E625510E16C6AA28B05E58B3EADC7D77EA32EE3684C4"
      "1C735D4F42B2FE2B5A4498988CAF01E1DFC42E801F19D8F8417CA4EFA3144E9972B948B451309F045E1C678330065D46E6C8260AD720663A"
      "FFC8DF985D8E5AB4D74CCEA266ED6A227C9F61BACF0968925A327368367EB5CF9507D21B85A3AB9F782A6DB927A013C6FD1C6201BFCE480D"
      "29BDCE706389AB4A735B5115F1E42A19FFB735617DD7EF2B46558DACDF352F33564C663E84D130F3FCBB81BC5CC125E3F772472F9A0350C1"
      "0D6B9B5ECEFE177514E8AF496E1E210FBC03571DDB222B3AA97E76BE5A7D7731756CFE3B1202237D38433F789F87B3FA");

  // PHASE 4
  auto client_cert = x509::cert_from_string(crypto::hex_to_str(moonlight_data.client_cert_base64, true));
  auto client_public_cert_signature = x509::get_cert_signature(client_cert);
  auto client_cert_public_key = x509::get_cert_public_key(client_cert);
  auto xml_p4 = moonlight::pair::client_pair(aes_key,
                                             server_challenge_ret,
                                             client_hash,
                                             moonlight_data.client_pairing_secret,
                                             client_public_cert_signature,
                                             client_cert_public_key);
  REQUIRE(xml_p4.get<int>("root.paired") == 1);
}

TEST_CASE("HTTP Pairing", "[MoonlightProtocol]") {
  PairingData moonlight_data;
  ServerData server_data;

  immer::box<state::AppState> app_state = {state::AppState{
      .host = {state::Host{.server_cert = server_data.server_cert,
                           .server_pkey = signature::create_key(server_data.server_pkey, true)}},
      .pairing_cache = std::make_shared<immer::atom<immer::map<std::string, state::PairCache>>>(),
      .pairing_atom = std::make_shared<immer::atom<immer::map<std::string, immer::box<events::PairSignal>>>>(),
      .event_bus = std::make_shared<events::EventBusType>()}};

  auto pair_handler = app_state->event_bus->register_handler<immer::box<events::PairSignal>>(
      [moonlight_data](const immer::box<events::PairSignal> &signal) {
        signal->user_pin->set_value(moonlight_data.pin);
      });

  auto cache_key = "1234@0.0.0.0";

  SECTION("Normal pairing flow") {
    auto phase_1 = endpoints::pair_phase1(app_state,
                                          "0.0.0.0",
                                          "1.1.1.1",
                                          moonlight_data.client_cert_base64,
                                          moonlight_data.salt,
                                          cache_key);
    // Phase 1
    auto result = phase_1->get_future().get();
    REQUIRE(result.status == SimpleWeb::StatusCode::success_ok);

    REQUIRE(app_state->pairing_cache->load().get().find(cache_key));
    auto client_cache = *(app_state->pairing_cache->load().get().find(cache_key));
    REQUIRE(crypto::str_to_hex(client_cache.aes_key) == "8A0191F59F31950D5DE3396901AA585D");

    // Phase 2
    auto phase_2 = endpoints::pair_phase2(app_state, client_cache, moonlight_data.client_challenge, cache_key);
    REQUIRE(phase_2.status == SimpleWeb::StatusCode::success_ok);
    REQUIRE(client_cache.server_secret.has_value());    // random
    REQUIRE(client_cache.server_challenge.has_value()); // random
    // Re-run so that we can make it deterministic
    {
      auto server_cert_sig = x509::get_cert_signature(server_data.server_cert);
      auto [xml_p2, server_secret_pair] = moonlight::pair::send_server_challenge(client_cache.aes_key,
                                                                                 moonlight_data.client_challenge,
                                                                                 server_cert_sig,
                                                                                 server_data.server_secret,
                                                                                 server_data.server_secret);
      auto [server_secret, server_challenge] = server_secret_pair;
      client_cache.server_secret = server_secret;
      client_cache.server_challenge = server_challenge;
    }

    // Phase 3
    auto phase_3 = endpoints::pair_phase3(app_state, client_cache, moonlight_data.server_challenge_resp, cache_key);
    REQUIRE(phase_3.status == SimpleWeb::StatusCode::success_ok);
    REQUIRE(client_cache.client_hash.has_value());
    REQUIRE(crypto::str_to_hex(client_cache.client_hash.value()) ==
            "3875FFF759355205355EFE5D3065CD776A06A806CAAE0CEFAEF22475D593CEA4");

    // Phase 4
    auto phase_4 = endpoints::pair_phase4(client_cache, moonlight_data.client_pairing_secret);
    INFO(xml_to_str(phase_4.xml));
    REQUIRE(phase_4.status == SimpleWeb::StatusCode::success_ok);
  }

  SECTION("Out of order protections") {
    PairCache client_cache = {};

    // Calling phase 2 before phase 1
    auto phase_2 = endpoints::pair_phase2(app_state, client_cache, moonlight_data.client_challenge, cache_key);
    REQUIRE(phase_2.status == SimpleWeb::StatusCode::client_error_bad_request);

    // Calling phase 1 twice
    auto phase_1 = endpoints::pair_phase1(app_state,
                                          "0.0.0.0",
                                          "1.1.1.1",
                                          moonlight_data.client_cert_base64,
                                          moonlight_data.salt,
                                          cache_key);
    // First time it works
    auto result = phase_1->get_future().get();
    REQUIRE(result.status == SimpleWeb::StatusCode::success_ok);

    client_cache = *(app_state->pairing_cache->load().get().find(cache_key)); // Copy it out for later steps

    // Second time should fail
    phase_1 = endpoints::pair_phase1(app_state,
                                     "0.0.0.0",
                                     "1.1.1.1",
                                     moonlight_data.client_cert_base64,
                                     moonlight_data.salt,
                                     cache_key);
    result = phase_1->get_future().get();
    REQUIRE(result.status == SimpleWeb::StatusCode::client_error_bad_request);
    REQUIRE(app_state->pairing_cache->load().get().find(cache_key) == nullptr); // We should have removed from the cache

    // Calling phase 3 before phase 2
    auto phase_3 = endpoints::pair_phase3(app_state, client_cache, moonlight_data.server_challenge_resp, cache_key);
    REQUIRE(phase_3.status == SimpleWeb::StatusCode::client_error_bad_request);

    // Calling phase 4 before phase 3
    auto phase_4 = endpoints::pair_phase4(client_cache, moonlight_data.client_pairing_secret);
    REQUIRE(phase_4.status == SimpleWeb::StatusCode::client_error_bad_request);
  }

  SECTION("Malformed challenges are rejected") {
    auto phase_1 = endpoints::pair_phase1(app_state,
                                          "0.0.0.0",
                                          "1.1.1.1",
                                          moonlight_data.client_cert_base64,
                                          moonlight_data.salt,
                                          cache_key);
    REQUIRE(phase_1->get_future().get().status == SimpleWeb::StatusCode::success_ok);
    auto client_cache = *(app_state->pairing_cache->load().get().find(cache_key));

    // 15 bytes: not a whole AES block, so the unpadded ECB decrypt fails
    auto bad_challenge = std::string("0102030405060708090a0b0c0d0e0f");
    auto bad_phase_2 = endpoints::pair_phase2(app_state, client_cache, bad_challenge, cache_key);
    REQUIRE(bad_phase_2.status == SimpleWeb::StatusCode::client_error_bad_request);
    REQUIRE(bad_phase_2.xml.get<int>("root.paired") == 0);

    client_cache.last_phase = state::PAIR_PHASE::GETSERVERCERT;
    REQUIRE(endpoints::pair_phase2(app_state, client_cache, moonlight_data.client_challenge, cache_key).status ==
            SimpleWeb::StatusCode::success_ok);

    auto bad_phase_3 = endpoints::pair_phase3(app_state, client_cache, bad_challenge, cache_key);
    REQUIRE(bad_phase_3.status == SimpleWeb::StatusCode::client_error_bad_request);
    REQUIRE(bad_phase_3.xml.get<int>("root.paired") == 0);
  }

  SECTION("Testing null params") {
    auto phase_1 = endpoints::pair_phase1(app_state, "0.0.0.0", "1.1.1.1", {}, {}, cache_key);
    auto result = phase_1->get_future().get();
    REQUIRE(result.status == SimpleWeb::StatusCode::success_ok); // There's no reason to fail here

    auto client_cache = *(app_state->pairing_cache->load().get().find(cache_key));
    auto phase_2 = endpoints::pair_phase2(app_state, client_cache, {}, cache_key);
    REQUIRE(phase_2.status == SimpleWeb::StatusCode::success_ok); // Again, no reason to fail

    auto phase_3 = endpoints::pair_phase3(app_state, client_cache, {}, cache_key);
    REQUIRE(phase_3.status == SimpleWeb::StatusCode::success_ok); // Same, no reason to fail

    auto phase_4 = endpoints::pair_phase4(client_cache, {});
    REQUIRE(phase_4.status == SimpleWeb::StatusCode::client_error_bad_request); // certificate check

    client_cache.client_cert = crypto::hex_to_str(moonlight_data.client_cert_base64, true);
    client_cache.last_phase = state::PAIR_PHASE::SERVERCHALLENGERESP;
    phase_4 = endpoints::pair_phase4(client_cache, {});
    REQUIRE(phase_4.status == SimpleWeb::StatusCode::client_error_bad_request); // signature check
  }
}

TEST_CASE("applist", "[MoonlightProtocol]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>();
  auto cfg = state::load_or_default("config.test.toml", event_bus, running_sessions);
  auto moonlight_profile = state::get_moonlight_profile(cfg);
  REQUIRE(moonlight_profile);
  immer::vector<immer::box<events::App>> apps = moonlight_profile.value()->apps->load();
  auto base_apps = apps | views::transform([](auto app) { return app->base; }) | to<immer::vector<moonlight::App>>();
  auto result = applist(base_apps);
  REQUIRE(xml_to_str(result) ==
          "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
          "<root status_code=\"200\">"
          "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>Firefox</AppTitle><ID>304556286</ID></App>"
          "<App><IsHdrSupported>0</IsHdrSupported><AppTitle>Test ball</AppTitle><ID>378473508</ID></App>"
          "</root>");
}

TEST_CASE("launch", "[MoonlightProtocol]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>();
  auto cfg = state::load_or_default("config.test.toml", event_bus, running_sessions);
  auto result = launch_success("192.168.1.1", "3021");
  REQUIRE(xml_to_str(result) == "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
                                "<root status_code=\"200\">"
                                "<sessionUrl0>rtsp://192.168.1.1:3021</sessionUrl0>"
                                "<gamesession>1</gamesession>"
                                "</root>");
}

TEST_CASE("Multiple users", "[HTTP]") {
  auto event_bus = std::make_shared<events::EventBusType>();
  auto paired_clients = std::shared_ptr<immer::atom<state::PairedClientList>>();
  auto app_state = state::AppState{
      .config = state::Config{.paired_clients = paired_clients},
      .host = {},
      .pairing_cache = std::make_shared<immer::atom<immer::map<std::string, state::PairCache>>>(),
      .event_bus = event_bus,
      .running_sessions = std::make_shared<immer::atom<immer::vector<events::StreamSession>>>()};

  auto client1 = state::PairedClient{.app_state_folder = "test"};
  auto app1 = events::App{.base = moonlight::App{.title = "test_app"}};
  auto client1_ip = "0.0.0.0";
  auto client1_headers = SimpleWeb::CaseInsensitiveMultimap{{"rikey", "1234"}, {"rikeyid", "5678"}};
  auto session1 = endpoints::https::create_run_session(client1_headers, client1_ip, client1, app_state, app1);

  REQUIRE(session1->video_stream_port == 48100);
  REQUIRE(session1->audio_stream_port == 48200);

  app_state.running_sessions->update([session1](auto &sessions) { return sessions.push_back(*session1); });
  auto session2 = endpoints::https::create_run_session(client1_headers, client1_ip, client1, app_state, app1);

  REQUIRE(session2->video_stream_port == 48100);
  REQUIRE(session2->audio_stream_port == 48200);

  // Saving only the second session
  app_state.running_sessions->update(
      [session2](auto &sessions) { return immer::vector<events::StreamSession>{*session2}; });
  // We should now assign back the now available [48100, 48200] ports
  auto session3 = endpoints::https::create_run_session(client1_headers, client1_ip, client1, app_state, app1);

  REQUIRE(session3->video_stream_port == 48100);
  REQUIRE(session3->audio_stream_port == 48200);

  // Saving all 3 sessions (even if one is a duplicate)
  app_state.running_sessions->update([session1, session2, session3](auto &sessions) {
    return immer::vector<events::StreamSession>{*session1, *session2, *session3};
  });
  // We should now assign the 2nd port (even if we have 3 sessions) because of port clash
  auto session4 = endpoints::https::create_run_session(client1_headers, client1_ip, client1, app_state, app1);

  REQUIRE(session4->video_stream_port == 48100);
  REQUIRE(session4->audio_stream_port == 48200);
}
