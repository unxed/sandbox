#ifndef FASTSTONE_SCROLL_QUERY_PROBE_H
#define FASTSTONE_SCROLL_QUERY_PROBE_H

#include <windows.h>
#include <commctrl.h>
#include <stdint.h>

#define SCROLL_PROBE_MAPPING_PREFIX "Local\\LunobotScrollProbe-"
#define SCROLL_PROBE_MAX_WHEEL_MESSAGES 128
/* Keep the complete early module inventory for known startup baselines (35
   modules); truncation remains explicit if a future run exceeds this bound. */
#define SCROLL_PROBE_MAX_PREENTRY_MODULES 64
#define SCROLL_PROBE_MAX_PREENTRY_IMPORTS 64
#define SCROLL_PROBE_MAX_DELAY_IMPORTS 128
#define SCROLL_PROBE_MAX_DYNAMIC_RESOLUTIONS 512

typedef struct {
    char module[MAX_PATH];
    char api[40];
    uintptr_t resolved_address;
} ScrollProbePreentryImport;

typedef struct {
    char module[MAX_PATH];
    char library[MAX_PATH];
    char api[40];
} ScrollProbeDelayImport;

typedef struct {
    char module[MAX_PATH];
    char api[40];
    char symbol[80];
    uintptr_t module_handle;
    uintptr_t resolved_address;
    BOOL is_ordinal;
    WORD ordinal;
} ScrollProbeDynamicResolution;

typedef struct {
    HWND hwnd;
    UINT message;
    WPARAM wParam;
    LPARAM lParam;
    LRESULT result;
    LONG hook_phase;
    LONG relation_depth;
    char class_name[64];
} ScrollProbeWheelMessage;

typedef struct {
    HWND hwnd;
    uintptr_t window_proc;
    uintptr_t class_proc;
    char class_name[64];
    char window_module[MAX_PATH];
    char class_module[MAX_PATH];
    uintptr_t window_module_base;
    uintptr_t window_proc_rva;
    uintptr_t class_module_base;
    uintptr_t class_proc_rva;
    DWORD window_module_type;
    DWORD class_module_type;
    DWORD window_module_error;
    DWORD class_module_error;
} ScrollProbeWindowProc;

typedef struct {
    HWND hwnd;
    volatile LONG preentry_installed;
    DWORD preentry_tick;
    DWORD preentry_module_count;
    DWORD preentry_module_error;
    volatile LONG runtime_late_module_observations;
    DWORD runtime_module_error;
    BOOL preentry_module_truncated;
    char preentry_modules[SCROLL_PROBE_MAX_PREENTRY_MODULES][MAX_PATH];
    DWORD preentry_import_count;
    BOOL preentry_import_truncated;
    ScrollProbePreentryImport preentry_imports[SCROLL_PROBE_MAX_PREENTRY_IMPORTS];
    DWORD delay_import_count;
    BOOL delay_import_truncated;
    DWORD delay_import_unsupported;
    ScrollProbeDelayImport delay_imports[SCROLL_PROBE_MAX_DELAY_IMPORTS];
    volatile LONG dynamic_resolution_count;
    BOOL dynamic_resolution_truncated;
    ScrollProbeDynamicResolution dynamic_resolutions[SCROLL_PROBE_MAX_DYNAMIC_RESOLUTIONS];
    volatile LONG done;
    volatile LONG wheel_count;
    DWORD return_hook_error;
    DWORD hook_error;
    BOOL direct_probe;
    LONG direct_before;
    LONG direct_after;
    LRESULT direct_result;
    ScrollProbeWheelMessage wheel_messages[SCROLL_PROBE_MAX_WHEEL_MESSAGES];
    volatile LONG window_proc_count;
    ScrollProbeWindowProc window_procs[9];
    BOOL info_ok;
    DWORD info_error;
    SCROLLINFO info;
    BOOL bar_ok;
    DWORD bar_error;
    SCROLLBARINFO bar;
} ScrollProbeResult;

#endif
