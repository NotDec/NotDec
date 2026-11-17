#ifndef _NOTDEC_UTILS_LOGGING_H_
#define _NOTDEC_UTILS_LOGGING_H_

// Log severity shared by the CLI option and the wasm frontend options.  The
// numeric order matches the -log-level enum values.
enum log_level {
  level_emergent = 0,
  level_alert = 1,
  level_critical = 2,
  level_error = 3,
  level_warning = 4,
  level_notice = 5,
  level_info = 6,
  level_debug = 7
};

#endif
