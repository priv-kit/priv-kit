#pragma once

#include <stdint.h>
#include <sys/types.h>

inline constexpr uid_t ROOT_UID = 0;
inline constexpr uid_t SYSTEM_UID = 1000;
inline constexpr uid_t SHELL_UID = 2000;

inline constexpr char APP_PROCESS_PATH[] = "/system/bin/app_process";
// Invalid command arguments or configuration inferred from startup inputs.
inline constexpr int INVALID_STARTUP_INPUT_EXIT_CODE = 2;

// Accept parsed values without narrowing them to uid_t before validation.
inline constexpr bool is_supported_uid(int64_t uid) {
  return uid == ROOT_UID || uid == SYSTEM_UID || uid == SHELL_UID;
}

