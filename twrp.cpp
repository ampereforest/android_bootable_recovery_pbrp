/*
	Copyright 2012-2026 TeamWin / PitchBlack Recovery Project
	This file is part of PitchBlack Recovery Project (PBRP).

	PBRP is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.
*/

#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <android-base/properties.h>
#include <android-base/strings.h>
#include <cutils/properties.h>

#include "data.hpp"
#include "openrecoveryscript.hpp"
#include "partitions.hpp"
#include "set_metadata.h"
#include "twcommon.h"
#include "twrp_functions.hpp"
#include "variables.h"
#include "gui/gui.hpp"
#include "gui/objects.hpp"
#include "gui/pages.hpp"
#include "gui/twmsg.h"
#include "recovery_utils/battery_utils.h"
#include "startup/startup_args.hpp"
#include "twrpminui/minui.h"

#ifdef TW_INCLUDE_CRYPTO
#include "FsCrypt.h"
#include "Decrypt.h"
#endif

namespace fs = std::filesystem;

TWPartitionManager PartitionManager;
bool datamedia;

static void MonitorBattery();

static void startBatteryMonitor() {
  std::thread(MonitorBattery).detach();
}

static void RefreshPbDeviceVars() {
  const std::string brand = android::base::GetProperty("ro.product.brand", "Xiaomi");
  const std::string device = android::base::GetProperty("ro.product.device", "dada");
  const std::string model = android::base::GetProperty("ro.product.model", "Xiaomi 15");
  DataManager::SetValue("pb_device_manufacturer", brand);
  DataManager::SetValue("pb_device", device);
  DataManager::SetValue("pb_device_name", model);
  DataManager::SetValue("pb_ver", PB_MAIN_VERSION);
  DataManager::SetValue("pb_build", PB_BUILD);
  DataManager::SetValue("pb_maintainer", "ampereforest");
}

static void ProcessFastbootdMode() {
  LOGINFO("starting fastboot\n");

  if (android::base::GetBoolProperty("ro.boot.dynamic_partitions", false)) {
    PartitionManager.UnmapSuperDevices();
  }

  gui_msg(Msg("fastboot_console_msg=Entered Fastbootd mode..."));
  TWFunc::CheckAndRunScript("/system/bin/runatboot.sh", "boot");
  TWFunc::CheckAndRunScript("/system/bin/postfastboot.sh", "fastboot");
}

static void legacy_fastbootd_page() {
  if (gui_startPage("fastboot", 1, 1) != 0) {
    LOGERR("Failed to start fastbootd page.\n");
  }
}

static void DecryptPage(bool SkipDecryption, bool datamedia) {
  if (DataManager::GetIntValue(TW_IS_ENCRYPTED) != 0) {
    if (SkipDecryption) {
      LOGINFO("Skipping decryption\n");
      PartitionManager.UpdateSystemDetails(true);
    } else if (DataManager::GetIntValue(TW_CRYPTO_PWTYPE) != 0) {
      LOGINFO("Is encrypted, do decrypt page first\n");
      if (DataManager::GetIntValue(TW_IS_FBE))
        DataManager::SetValue("tw_crypto_user_id", "0");
      if (gui_startPage("decrypt", 1, 1) != 0) {
        LOGERR("Failed to start decrypt GUI page.\n");
      }
    }
  } else if (datamedia) {
    PartitionManager.UpdateSystemDetails(true);
    if (tw_get_default_metadata(DataManager::GetCurrentStoragePath().c_str()) != 0) {
      LOGINFO("Failed to get default contexts and file mode for storage files.\n");
    } else {
      LOGINFO("Got default contexts and file mode for storage files.\n");
    }
  }
}

static void PrepareRecoveryProperties() {
#if defined(TW_INCLUDE_LIBRESETPROP)
  for (const std::string& prop : std::initializer_list<std::string>{
    "ro.build.date.utc", "ro.bootimage.build.date.utc",
    "ro.vendor.build.date.utc", "ro.system.build.date.utc",
    "ro.system_ext.build.date.utc", "ro.product.build.date.utc",
    "ro.odm.build.date.utc",
  }) {
    TWFunc::OverrideProperty(prop, "0");
    LOGINFO("Overriding %s with value: \"0\"\n", prop.c_str());
  }
#if defined(TW_OVERRIDE_SYSTEM_PROPS)
  std::stringstream override_props(EXPAND(TW_OVERRIDE_SYSTEM_PROPS));
  std::string current_prop;

  std::vector<std::string> partition_list;
  partition_list.emplace_back(TWPartitionManager::GetAndroidRootPath());
#ifdef TW_OVERRIDE_PROPS_ADDITIONAL_PARTITIONS
  auto additional_partitions = TWFunc::SplitString(TW_OVERRIDE_PROPS_ADDITIONAL_PARTITIONS, " ");
  partition_list.reserve(partition_list.size() + additional_partitions.size());
  for (auto& part : additional_partitions) partition_list.push_back(std::move(part));
#endif
  std::vector<std::string> build_prop_list = { "build.prop" };
#ifdef TW_SYSTEM_BUILD_PROP_ADDITIONAL_PATHS
  auto additional_build_props = TWFunc::SplitString(TW_SYSTEM_BUILD_PROP_ADDITIONAL_PATHS, ";");
  build_prop_list.reserve(build_prop_list.size() + additional_build_props.size());
  for (auto& build_prop : additional_build_props) build_prop_list.push_back(std::move(build_prop));
#endif
  while (getline(override_props, current_prop, ';')) {
    std::string other_prop;
    if (const auto eq_pos = current_prop.find('='); eq_pos != std::string::npos) {
      other_prop = current_prop.substr(eq_pos + 1);
      current_prop = current_prop.substr(0, eq_pos);
    } else {
      other_prop = current_prop;
    }
    other_prop = android::base::Trim(other_prop);
    current_prop = android::base::Trim(current_prop);

    for (const auto& partition_mount_point : partition_list) {
      for (const auto& prop_file : build_prop_list) {
        std::string sys_val = TWFunc::GetPropertyFromPartition(other_prop, PartitionManager,
                                                          partition_mount_point.c_str(), prop_file);
        if (!sys_val.empty()) {
          int error = TWFunc::OverrideProperty(current_prop, sys_val);
          if (error) {
            LOGERR("Failed overriding property %s, error_code: %d\n", current_prop.c_str(), error);
          }
          if (partition_mount_point == partition_list.back()) {
            PartitionManager.UnmountByPath(partition_mount_point, false);
          }
          goto exit;
        }
      }
      PartitionManager.UnmountByPath(partition_mount_point, false);
    }
  exit:
    continue;
  }
#endif
#endif
}

static void ProcessRecoveryMode(const bool skip_decryption) {
  const int crash_counter = std::stoi(android::base::GetProperty("twrp.crash_counter", "-1")) + 1;
  android::base::SetProperty("twrp.crash_counter", std::to_string(crash_counter));

  if (crash_counter == 0) {
    property_list([](const char* key, const char* value, void*) {
      printf("%s=%s\n", key, value);
    }, nullptr);
    printf("\n");
  } else {
    printf("twrp.crash_counter=%d\n", crash_counter);
  }

  TWFunc::CheckAndRunScript("/system/bin/runatboot.sh", "boot");
  TWFunc::CheckAndRunScript("/system/bin/postrecoveryboot.sh", "recovery");

#ifdef TW_INCLUDE_CRYPTO
  android::keystore::syncKeystoreDb();
#endif
  DecryptPage(skip_decryption, datamedia);

  TWFunc::CheckSelinuxSupport();
  gui_loadCustomResources();
  PartitionManager.OutputPartitionLogging();

  if (crash_counter == 0) TWFunc::FixupTimeOnBoot();

  DataManager::LoadTWRPFolderInfo();
  RefreshPbDeviceVars();

  std::string cache_dir = TWFunc::GetLogDir();
  if (cache_dir == DATA_LOGS_DIR) cache_dir = "/data/cache";
  if (const std::string ors_file = cache_dir + "/recovery/openrecoveryscript";
    (DataManager::GetIntValue(TW_IS_ENCRYPTED) == 0 || skip_decryption) &&
    (TWFunc::IsPathExists(SCRIPT_FILE_TMP) || TWFunc::IsPathExists(ors_file))) {
    OpenRecoveryScript::Run_OpenRecoveryScript();
  }

#ifdef TW_HAS_MTP
  const std::string mtp_crash_check = android::base::GetProperty("mtp.crash_check", "0");
  const bool try_mtp = DataManager::GetIntValue("tw_mtp_enabled")
      && mtp_crash_check == "0" && !crash_counter
      && (!DataManager::GetIntValue(TW_IS_ENCRYPTED) ||
          DataManager::GetIntValue(TW_IS_DECRYPTED));
  if (try_mtp) {
    android::base::SetProperty("mtp.crash_check", "1");
    LOGINFO("Starting MTP\n");
    if (!PartitionManager.EnableMtp()) PartitionManager.DisableMtp();
    else gui_msg("mtp_enabled=MTP Enabled");
    android::base::SetProperty("mtp.crash_check", "0");
  } else if (mtp_crash_check != "0") {
    gui_warn("mtp_crash=MTP Crashed, not starting MTP on boot.");
    DataManager::SetValue("tw_mtp_enabled", 0);
    PartitionManager.DisableMtp();
  } else if (crash_counter == 1) {
    LOGINFO("PBRP crashed; disabling MTP as a precaution.\n");
    PartitionManager.DisableMtp();
  }
#endif

  TWPartition* sys = PartitionManager.FindPartitionByPath(TWPartitionManager::GetAndroidRootPath());
  TWPartition* ven = PartitionManager.FindPartitionByPath("/vendor");
  if (sys) {
    if (sys->GetSuperStatus()) {
#ifdef TW_INCLUDE_CRYPTO
      std::string recovery_log_dir = std::string(DATA_LOGS_DIR) + "/recovery";
      if (!TWFunc::IsPathExists(recovery_log_dir)) {
        if (!TWPartitionManager::RecreateLogsDir())
          LOGERR("Unable to create log directory for PBRP\n");
      }
#endif
    } else {
      if (const int mount_system_ro = DataManager::GetIntValue("tw_mount_system_ro");
        (mount_system_ro == 0 && sys->CheckLifetimeWrites() == 0) || mount_system_ro == 2) {
        if (DataManager::GetIntValue("tw_never_show_system_ro_page") == 0) {
          DataManager::SetValue("tw_back", "main");
          if (gui_startPage("system_readonly", 1, 1) != 0) {
            LOGERR("Failed to start system_readonly GUI page.\n");
          }
        } else if (mount_system_ro == 0) {
          sys->ChangeMountReadOnly(false);
          if (ven) ven->ChangeMountReadOnly(false);
        }
      } else if (mount_system_ro != 1) {
        sys->ChangeMountReadOnly(false);
        if (ven) ven->ChangeMountReadOnly(false);
      }
    }
  }

  TWFunc::UpdateLogFile();
  TWFunc::DisableStockRecoveryReplace();
}

static bool run_early_startup() {
  printf("=> Linking mtab\n");
  symlink("/proc/mounts", "/etc/mtab");
  std::string fstab_filename = "/etc/twrp.fstab";
  if (!TWFunc::IsPathExists(fstab_filename)) {
    fstab_filename = "/etc/recovery.fstab";
  }
  printf("=> Processing %s\n", fstab_filename.c_str());
  if (!PartitionManager.ProcessFstab(fstab_filename, true, true)) {
    LOGERR("Failing out of recovery due to problem with fstab.\n");
    return false;
  }

  PrepareRecoveryProperties();
  if (!PartitionManager.SetupFstabPartitions(true)) return false;

  DataManager::ReadSettingsFile();
  TWFunc::ClearBootloaderMessage();
  return true;
}

static bool run_fastboot_startup() {
  printf("=> Linking mtab\n");
  symlink("/proc/mounts", "/etc/mtab");
  std::string fstab_filename = "/etc/twrp.fstab";
  if (!TWFunc::IsPathExists(fstab_filename)) {
    fstab_filename = "/etc/recovery.fstab";
  }
  printf("=> Processing %s\n", fstab_filename.c_str());
  if (!PartitionManager.ProcessFstab(fstab_filename, true, false)) {
    LOGERR("Failing out of recovery due to problem with fstab.\n");
    return false;
  }
#ifdef TW_LOAD_VENDOR_MODULES
  std::vector<std::string> prepareParts = {
    "/system_root",
    "/vendor",
    "/vendor_dlkm",
    "/odm"
  };
  for (auto& preparePart : prepareParts) {
    TWPartition *part = PartitionManager.FindPartitionByPath(preparePart);
    if (part) PartitionManager.PrepareSuperVolume(part);
  }
#endif

  DataManager::ReadSettingsFile();
  TWFunc::ClearBootloaderMessage();
  ProcessFastbootdMode();
  return android::base::SetProperty("twrp.storage.ready", "1");
}

static void Reboot() {
  gui_msg(Msg("rebooting=Rebooting..."));
  TWFunc::UpdateLogFile();
  std::string reboot_arg;
  DataManager::GetValue("tw_reboot_arg", reboot_arg);
  if (reboot_arg == "recovery") TWFunc::TwReboot(RECOVERY);
  else if (reboot_arg == "poweroff") TWFunc::TwReboot(POWER_OFF);
  else if (reboot_arg == "bootloader") TWFunc::TwReboot(BOOTLOADER);
  else if (reboot_arg == "download") TWFunc::TwReboot(DOWNLOAD);
  else if (reboot_arg == "edl") TWFunc::TwReboot(EDL);
  else if (reboot_arg == "fastboot") TWFunc::TwReboot(FSATBOOTD);
  else TWFunc::TwReboot(SYSTEM);
}

static constexpr auto kBatteryPollInterval = std::chrono::milliseconds(250);

#ifdef TW_USE_LEGACY_BATTERY_SERVICES
static constexpr int kBatteryHiddenSentinelLow = 0;
static constexpr int kBatteryHiddenSentinelHigh = 101;

static BatteryInfo ReadLegacyBattery() {
#ifdef TW_CUSTOM_BATTERY_PATH
  const auto battery_path = fs::path(TW_CUSTOM_BATTERY_PATH);
#else
  const auto battery_path = fs::path("/sys/class/power_supply/battery");
#endif
  const std::string cap_path = battery_path / "capacity";
  const std::string st_path = battery_path / "status";
  BatteryInfo battery_info{};
  if (std::ifstream f(cap_path); f) {
    if (std::string line; std::getline(f, line)) {
      const int v = std::stoi(line);
      battery_info.capacity = v > 100 ? kBatteryHiddenSentinelHigh
                                      : (v < 0 ? kBatteryHiddenSentinelLow : v);
    }
  }
  if (std::ifstream f(st_path); f) {
    std::string line;
    battery_info.charging = std::getline(f, line) && line == "Charging";
  }
  return battery_info;
}
#endif

static void MonitorBattery() {
  for (;;) {
#ifdef TW_USE_LEGACY_BATTERY_SERVICES
    const auto [charging, capacity] = ReadLegacyBattery();
#else
    const auto [charging, capacity] = GetBatteryInfo();
#endif
    DataManager::SetValue("tw_battery", std::format("{}%{}", capacity, charging ? "+" : ""));
    std::this_thread::sleep_for(kBatteryPollInterval);
  }
}

int main(int argc, char* argv[]) {
  umask(0);

  freopen(TMP_LOG_FILE, "a", stdout);
  setbuf(stdout, nullptr);
  freopen(TMP_LOG_FILE, "a", stderr);
  setbuf(stderr, nullptr);

  signal(SIGPIPE, SIG_IGN);

  if (argc == 3 && strcmp(argv[1], "--adbd") == 0) {
    android::base::SetProperty("ctl.stop", "adbd");
    return 0;
  }

#ifdef RECOVERY_SDCARD_ON_DATA
  datamedia = true;
#endif

  android::base::SetProperty("ro.twrp.boot", "1");
  android::base::SetProperty("ro.twrp.version", TWFunc::GetTwrpVersion());
  android::base::SetProperty("ro.pb.version", PB_BUILD);

#ifdef TARGET_OTA_ASSERT_DEVICE
  android::base::SetProperty("ro.twrp.target.devices", TARGET_OTA_ASSERT_DEVICE);
#endif

  const time_t startup_time = time(nullptr);
  printf("Starting PitchBlack Recovery %s-%s on %s (pid %d)\n",
         TWFunc::GetTwrpVersion().c_str(), TW_GIT_REVISION,
         ctime(&startup_time), getpid());

  DataManager::SetDefaultValues();
  RefreshPbDeviceVars();
  StartupArgs startup;
  startup.Parse(&argc, &argv);
  const bool fastboot = startup.GetFastbootMode();
  android::base::SetProperty(TW_FASTBOOT_MODE_PROP, fastboot ? "1" : "0");

  TWFunc::SetBrightness(DataManager::GetStrValue("tw_brightness"));
  startBatteryMonitor();

  printf("Starting the PitchBlack Recovery UI (splash)...\n");
  if (gui_init() != 0) {
    LOGERR("Unable to initialize PBRP display/splash.\n");
  }

  if (!(fastboot ? run_fastboot_startup() : run_early_startup())) {
    return -1;
  }

  if (gui_loadResources() != 0) {
    LOGERR("Unable to load PBRP UI resources.\n");
  }
  PageManager::LoadLanguage(DataManager::GetStrValue("tw_language"));
  GUIConsole::Translate_Now();
  RefreshPbDeviceVars();

  if (fastboot) {
    legacy_fastbootd_page();
    TWFunc::UpdateIntentFile(startup.GetIntent());
    Reboot();
    return 0;
  }

  ProcessRecoveryMode(startup.ShouldSkipDecryption());
  gui_start();

  TWFunc::UpdateIntentFile(startup.GetIntent());
  Reboot();
  return 0;
}
