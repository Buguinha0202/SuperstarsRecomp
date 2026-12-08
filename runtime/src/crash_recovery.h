#pragma once

#include <string>
#include <vector>

namespace nx::crash_recovery {

struct CrashReportInfo {
    std::string version;
    std::string gpu;
    std::string active_nro;
    std::string reason;
    std::string report_path;
    std::string reports_dir;
    std::string markdown_body;
    std::string github_url;
};

struct SaveBackupInfo {
    std::string id;
    std::string display_time;
    std::string full_path;
};

// Called early in boot(), right after the initial log() call rotates nx.log -> nx.log.prev.
// Detects if the previous session left session.lock behind (unclean exit/crash) or NX_TEST_CRASH_MODAL=1,
// saves a sanitized crash report into <data_root>/crash_reports/, and arms the boot recovery modal.
void on_boot();

// Called on clean process exit (exit_process(0)) to remove session.lock.
void on_clean_exit();

// Runtime metadata updates so crash/bug reports know GPU, active minigame NRO, and fatal error reason.
void set_gpu_name(const char* name);
void set_active_nro(const char* name);
void record_fatal(const char* msg);

// Boot recovery modal state.
bool has_pending_crash();
CrashReportInfo pending_crash_info();
void dismiss_pending_crash();

// On-demand bug report from F1 -> System ("Report a bug").
CrashReportInfo create_bug_report(const std::string& settings_summary);

// Automatic rolling save backups (up to 5 newest snapshots under <data_root>/save_backups/).
void backup_current_save();
std::vector<SaveBackupInfo> list_save_backups();
bool restore_save_backup(const std::string& backup_id, std::string& out_error);

}  // namespace nx::crash_recovery
