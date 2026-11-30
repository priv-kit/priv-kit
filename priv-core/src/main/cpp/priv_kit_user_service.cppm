module;

#include <android/api-level.h>
#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <limits.h>
#include <linux/capability.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "priv_kit_common.h"

export module privkit.user_service;

namespace {
using Capabilities = __user_cap_data_struct[_LINUX_CAPABILITY_U32S_3];
constexpr unsigned int CAPABILITY_COUNT =
    _LINUX_CAPABILITY_U32S_3 * sizeof(__user_cap_data_struct{}.permitted) * CHAR_BIT;

// Prefer the device's actual group profile, including OEM additions.
bool read_process_groups(uid_t target_uid, gid_t **groups, size_t *count) {
  DIR *proc = opendir("/proc");
  if (proc == nullptr)
    return false;
  while (dirent *entry = readdir(proc)) {
    char *end = nullptr;
    const long pid = strtol(entry->d_name, &end, 10);
    if (pid <= 0 || *end != '\0')
      continue;
    char path[PATH_MAX];
    if (target_uid == SHELL_UID) {
      snprintf(path, sizeof(path), "/proc/%ld/exe", pid);
      char executable[PATH_MAX];
      const ssize_t length = readlink(path, executable, sizeof(executable) - 1);
      if (length <= 0)
        continue;
      executable[length] = '\0';
      const char *basename = strrchr(executable, '/');
      if (basename == nullptr || strcmp(basename + 1, "adbd") != 0)
        continue;
    }
    snprintf(path, sizeof(path), "/proc/%ld/status", pid);
    FILE *status = fopen(path, "re");
    if (status == nullptr)
      continue;
    char *line = nullptr;
    size_t capacity = 0;
    bool trusted_uid = false;
    bool matched_name = target_uid == SHELL_UID;
    gid_t *values = nullptr;
    size_t size = 0;
    while (getline(&line, &capacity, status) >= 0) {
      unsigned int uid = UINT_MAX;
      if (sscanf(line, "Uid:\t%u", &uid) == 1) {
        trusted_uid = uid == target_uid || (target_uid == SHELL_UID && uid == ROOT_UID);
      }
      if (target_uid == SYSTEM_UID && strcmp(line, "Name:\tsystem_server\n") == 0)
        matched_name = true;
      if (strncmp(line, "Groups:", 7) != 0)
        continue;
      if (!matched_name || !trusted_uid)
        break;
      const long limit = sysconf(_SC_NGROUPS_MAX);
      if (limit <= 0)
        break;
      values = static_cast<gid_t *>(malloc(static_cast<size_t>(limit) * sizeof(gid_t)));
      if (values == nullptr)
        break;
      char *cursor = line + 7;
      bool valid = true;
      while (true) {
        while (*cursor == ' ' || *cursor == '\t')
          ++cursor;
        if (*cursor == '\n' || *cursor == '\0')
          break;
        errno = 0;
        const unsigned long value = strtoul(cursor, &end, 10);
        if (end == cursor || errno != 0 || value > UINT_MAX || size >= static_cast<size_t>(limit)) {
          valid = false;
          break;
        }
        values[size++] = static_cast<gid_t>(value);
        cursor = end;
      }
      if (!valid) {
        free(values);
        values = nullptr;
      }
      break;
    }
    free(line);
    fclose(status);
    if (values != nullptr) {
      *groups = values;
      *count = size;
      closedir(proc);
      return true;
    }
  }
  closedir(proc);
  return false;
}

int fail(const char *operation) {
  fprintf(stderr, "UserService %s failed: %s\n", operation, strerror(errno));
  return 1;
}

void warn(const char *operation) {
  fprintf(stderr, "UserService %s failed: %s; some capabilities may not survive exec\n", operation, strerror(errno));
}

// AOSP drop_privileges() baselines (also checked through Android 17):
// https://android.googlesource.com/platform/system/core/+/android-8.0.0_r1/adb/daemon/main.cpp
// https://android.googlesource.com/platform/system/core/+/android-8.1.0_r1/adb/daemon/main.cpp
// https://android.googlesource.com/platform/packages/modules/adb/+/android-12.0.0_r1/daemon/main.cpp
// https://android.googlesource.com/platform/packages/modules/adb/+/android-12.1.0_r1/daemon/main.cpp
// 8.1 adds UHID; 12 adds EXT_DATA_RW/EXT_OBB_RW; 12L adds READTRACEFS.
struct ShellGroup {
  gid_t gid;
  int min_api_level;
};

constexpr ShellGroup AOSP_SHELL_GROUPS[] = {
    {1011, 26}, // AID_ADB
    {1007, 26}, // AID_LOG
    {1004, 26}, // AID_INPUT
    {3003, 26}, // AID_INET
    {3002, 26}, // AID_NET_BT
    {3001, 26}, // AID_NET_BT_ADMIN
    {1028, 26}, // AID_SDCARD_R
    {1015, 26}, // AID_SDCARD_RW
    {3006, 26}, // AID_NET_BW_STATS
    {3009, 26}, // AID_READPROC
    {3011, 27}, // AID_UHID
    {1078, 31}, // AID_EXT_DATA_RW
    {1079, 31}, // AID_EXT_OBB_RW
    {3012, 32}, // AID_READTRACEFS
};
constexpr size_t AOSP_SHELL_GROUP_COUNT = sizeof(AOSP_SHELL_GROUPS) / sizeof(AOSP_SHELL_GROUPS[0]);

size_t aosp_shell_groups(int api_level, gid_t (&groups)[AOSP_SHELL_GROUP_COUNT]) {
  // Preserve the Android 8 baseline if the device API level is unavailable.
  if (api_level < __ANDROID_API_O__)
    api_level = __ANDROID_API_O__;
  size_t count = 0;
  for (const auto &group : AOSP_SHELL_GROUPS) {
    if (api_level >= group.min_api_level)
      groups[count++] = group.gid;
  }
  return count;
}

int compare_groups(const void *left, const void *right) {
  const auto a = *static_cast<const gid_t *>(left);
  const auto b = *static_cast<const gid_t *>(right);
  return (a > b) - (a < b);
}

int merge_groups(uid_t uid) {
  const int inherited_count = getgroups(0, nullptr);
  if (inherited_count < 0)
    return fail("getgroups");
  gid_t real_gid, effective_gid, saved_gid;
  if (getresgid(&real_gid, &effective_gid, &saved_gid) != 0)
    return fail("getresgid");

  gid_t *device_groups = nullptr;
  gid_t fallback_groups[AOSP_SHELL_GROUP_COUNT];
  size_t target_count = 0;
  const gid_t *target_groups = nullptr;
  if (uid == SYSTEM_UID || uid == SHELL_UID) {
    if (read_process_groups(uid, &device_groups, &target_count)) {
      target_groups = device_groups;
    } else if (uid == SHELL_UID) {
      const int api_level = android_get_device_api_level();
      target_count = aosp_shell_groups(api_level, fallback_groups);
      target_groups = fallback_groups;
      fprintf(stderr, "Cannot read adbd groups; merging AOSP shell groups for API %d without changing debugging state\n",
              api_level);
    } else {
      fprintf(stderr, "Cannot read system_server groups; retaining inherited groups\n");
    }
  }

  const gid_t identity_groups[] = {real_gid, effective_gid, saved_gid, uid};
  auto *groups = static_cast<gid_t *>(malloc((inherited_count + target_count) * sizeof(gid_t) + sizeof(identity_groups)));
  if (groups == nullptr) {
    free(device_groups);
    return fail("allocate groups");
  }
  const int inherited_result = getgroups(inherited_count, groups);
  if (inherited_result < 0) {
    free(device_groups);
    free(groups);
    return fail("getgroups");
  }
  size_t count = static_cast<size_t>(inherited_result);
  for (size_t i = 0; i < target_count; ++i)
    groups[count++] = target_groups[i];
  free(device_groups);
  for (gid_t group : identity_groups)
    groups[count++] = group;
  qsort(groups, count, sizeof(gid_t), compare_groups);
  size_t unique_count = 0;
  for (size_t i = 0; i < count; ++i) {
    if (unique_count == 0 || groups[i] != groups[unique_count - 1])
      groups[unique_count++] = groups[i];
  }
  const int result = setgroups(unique_count, groups);
  const int error = errno;
  free(groups);
  if (result != 0) {
    errno = error;
    return fail("setgroups");
  }
  return 0;
}

bool prepare_capabilities(Capabilities &caps) {
  __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  if (syscall(__NR_capget, &header, caps) != 0) {
    warn("capget before UID switch");
    return false;
  }
  for (const auto &word : caps) {
    if (word.permitted != 0) {
      if (prctl(PR_SET_KEEPCAPS, 1L, 0L, 0L, 0L) != 0)
        warn("PR_SET_KEEPCAPS");
      return true;
    }
  }
  return false;
}

void restore_capabilities(const Capabilities &saved) {
  __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
  Capabilities caps = {};
  if (syscall(__NR_capget, &header, caps) != 0) {
    warn("capget after UID switch");
    return;
  }
  for (size_t i = 0; i < _LINUX_CAPABILITY_U32S_3; ++i) {
    if ((saved[i].permitted & ~caps[i].permitted) != 0)
      fprintf(stderr, "UserService lost permitted capabilities during UID switch (word %zu: 0x%08x)\n",
              i, saved[i].permitted & ~caps[i].permitted);
    caps[i].effective = caps[i].permitted;
  }
  // Ambient capabilities must be both permitted and inheritable. New
  // inheritable bits are also constrained by the existing bounding set.
  for (unsigned int cap = 0; cap < CAPABILITY_COUNT; ++cap) {
    const unsigned int bit = CAP_TO_MASK(cap);
    if ((caps[CAP_TO_INDEX(cap)].permitted & bit) != 0 && prctl(PR_CAPBSET_READ, cap, 0L, 0L, 0L) == 1)
      caps[CAP_TO_INDEX(cap)].inheritable |= bit;
  }
  if (syscall(__NR_capset, &header, caps) != 0) {
    warn("restore capset");
    return;
  }
  unsigned int lost[_LINUX_CAPABILITY_U32S_3] = {};
  for (unsigned int cap = 0; cap < CAPABILITY_COUNT; ++cap) {
    const unsigned int bit = CAP_TO_MASK(cap);
    if ((caps[CAP_TO_INDEX(cap)].permitted & bit) != 0 &&
        prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, cap, 0L, 0L) != 0)
      lost[CAP_TO_INDEX(cap)] |= bit;
  }
  if ((lost[0] | lost[1]) != 0)
    fprintf(stderr, "UserService cannot carry capabilities 0x%08x%08x across exec via ambient capabilities\n",
            lost[1], lost[0]);
}
} // namespace

export int start_user_service(int argc, char **argv) {
  if (argc < 3 || strcmp(argv[2], APP_PROCESS_PATH) != 0) {
    fprintf(stderr, "Usage: UserService launcher <uid> %s ...\n", APP_PROCESS_PATH);
    return INVALID_STARTUP_INPUT_EXIT_CODE;
  }
  char *end = nullptr;
  const long requested = strtol(argv[1], &end, 10);
  if (*end != '\0' || end == argv[1] || !is_supported_uid(requested)) {
    fprintf(stderr, "Unsupported UserService UID: %s\n", argv[1]);
    return INVALID_STARTUP_INPUT_EXIT_CODE;
  }
  const auto uid = static_cast<uid_t>(requested);
  if (getuid() != uid) {
    if (merge_groups(uid) != 0)
      return 1;
    Capabilities caps = {};
    const bool restore_caps = uid != ROOT_UID && prepare_capabilities(caps);
    if (setresgid(uid, uid, uid) != 0)
      return fail("setresgid");
    if (setresuid(uid, uid, uid) != 0)
      return fail("setresuid");
    if (restore_caps)
      restore_capabilities(caps);
  }
  execv(argv[2], argv + 2);
  return fail("exec app_process");
}
