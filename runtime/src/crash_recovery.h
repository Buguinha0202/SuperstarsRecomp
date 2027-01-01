#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nx::crash_recovery {

struct CrashReportInfo {
    bool is_crash = false;
    std::string version;
    std::string os;
    std::string gpu;
    std::string driver;
    std::string active_nro;
    std::string settings;
    std::string reason;
    std::string breadcrumbs_text;
    std::string report_filename;
    std::string report_text;
    std::string report_path;
    std::string reports_dir;
    std::string markdown_body;
};

struct SaveBackupInfo {
    std::string id;
    std::string display_time;
    std::string full_path;
};

enum class ReportSendState { Idle, Sending, Sent, Failed };

struct ReportSendStatus {
    ReportSendState state = ReportSendState::Idle;
    uint64_t sequence = 0;      // increments on each state change/attempt
    std::string report_id;      // e.g. "SR-A1B2C3" when Sent
    std::string error_message;  // human-readable when Failed
};

// Called early in boot(), right after the initial log() call rotates nx.log -> nx.log.prev.
// Detects if the previous session left session.lock behind (unclean exit/crash) or NX_TEST_CRASH_MODAL=1,
// saves a sanitized crash report into <data_root>/crash_reports/, and arms the boot recovery modal.
void on_boot();

// Called on clean process exit (exit_process(0)) to remove session.lock.
void on_clean_exit();

// Pre-caches executable path so crash handlers can spawn --crash-dialog with zero heap allocations.
void arm_crash_dialog_spawn();
void spawn_crash_dialog_now();
int run_crash_dialog_process();

// Runtime metadata updates so crash/bug reports know GPU, driver, active minigame NRO, settings, and fatal reason.
void set_gpu_name(const char* name);
void set_gpu_info(const char* name, const char* driver);
void set_settings_summary(const std::string& summary);
void set_active_nro(const char* name);
void record_fatal(const char* msg);

// Boot recovery modal state.
bool has_pending_crash();
CrashReportInfo pending_crash_info();
void dismiss_pending_crash();

// On-demand bug report from F1 -> System ("Report a bug").
CrashReportInfo create_bug_report(const std::string& settings_summary);

// 1-click Discord report bridge upload.
std::string report_endpoint_url();
void reset_send_status();
bool submit_report_async(const CrashReportInfo& info, const std::string& user_note);
ReportSendStatus send_status();
bool submit_report_sync(const CrashReportInfo& info, const std::string& user_note,
                        std::string& out_report_id, std::string& out_error);

// Automatic rolling save backups (up to 5 newest snapshots under <data_root>/save_backups/).
void backup_current_save();
std::vector<SaveBackupInfo> list_save_backups();
bool restore_save_backup(const std::string& backup_id, std::string& out_error);

}  // namespace nx::crash_recovery
