#pragma once

#include <stdint.h>
#include "ue_capture_audio_abi.h"

#ifdef UECAP_EXPORTS
#define UECAP_API __declspec(dllexport)
#else
#define UECAP_API __declspec(dllimport)
#endif

extern "C" {

// Native UE4SS C++ Mod entrypoints (`Mods/UECapture/dlls/main.dll`, zero static `UE4SS.dll` import!).
UECAP_API void* start_mod(void);
UECAP_API void  uninstall_mod(void* mod_ptr);

// Native C Control & Diagnostic API (used by synthetic benchmarks, offline ABI checks, and host tools).
UECAP_API int  uecap_initialize(const wchar_t* mod_root_dir);
UECAP_API void uecap_shutdown(void);
UECAP_API int  uecap_command_json(const char* request_utf8, char* out_buf, int out_buf_cap);
UECAP_API void uecap_notify_game_tick(void);

// Test/verification helpers (no Lua baggage).
UECAP_API void     uecap_set_gt_bridge_active_for_test(int active);
UECAP_API void     uecap_set_external_engine_ack_for_test(int allow);
UECAP_API int      uecap_verify_ue4ss_pe_abi(const wchar_t* ue4ss_dll_path, char* out_buf, int out_buf_cap);
UECAP_API int      uecap_wait_deferred_teardowns_for_test(uint32_t timeout_ms);
UECAP_API uint32_t uecap_get_quarantined_runtime_count_for_test(void);
UECAP_API void     uecap_set_fail_deferred_teardown_thread_for_test(int fail_once);
UECAP_API void     uecap_set_teardown_wait_timeout_ms_for_test(uint32_t timeout_ms);
UECAP_API void     uecap_set_late_probe_delay_ms_for_test(uint32_t delay_ms);
UECAP_API void     uecap_set_late_probe_barriers_for_test(void* pre_reg_reached, void* pre_reg_hold, void* in_bind_com_reached, void* in_bind_com_hold);
UECAP_API int      uecap_run_late_probe_for_test(int mark_audio_unproven, uint32_t timeout_ms);
UECAP_API void     uecap_set_shutdown_probe_drain_timeout_ms_for_test(uint32_t timeout_ms);
UECAP_API void     uecap_set_post_init_late_fallback_delay_ms_for_test(uint32_t delay_ms);
UECAP_API int      uecap_initialize_early_for_test(const wchar_t* mod_root_dir);
UECAP_API void     uecap_notify_unreal_init_for_test(void);
UECAP_API void     uecap_arm_transient_detour_fault_once_for_test(void);
UECAP_API void     uecap_set_d3d12_slot0_hold_for_test(void* entered_evt, void* hold_evt);
UECAP_API int      uecap_query_d3d12_export_slots_for_test(uint32_t* out_count, int* out_slot0_retired, int* out_slot1_installed, void** out_orig0, void** out_orig1);
UECAP_API long     uecap_invoke_d3d12_create_slot0_for_test(void* adapter, uint32_t min_fl, const void* riid, void** pp_device);
UECAP_API void     uecap_set_short_circuit_excluded_audio_async_for_test(int enable);
UECAP_API uint32_t uecap_get_excluded_audio_async_count_for_test(void);
UECAP_API void     uecap_set_test_activate_audio_async_backend_for_test(void* fn);
UECAP_API void     uecap_bind_mmdevice_enumerator_for_test(void* enumerator);
UECAP_API void     uecap_bind_audio_client_for_test(void* audio_client);
UECAP_API void     uecap_set_observed_session_mute_for_test(int muted);
UECAP_API void     uecap_set_one_frame_lag_verified_for_test(int verified);
UECAP_API uint32_t uecap_get_quarantined_audio_provider_count_for_test(void);
UECAP_API void     uecap_set_start_audio_barriers_for_test(void* entered_evt, void* hold_evt);
UECAP_API int      uecap_wait_worker_idle_hook_sweep_for_test(uint32_t timeout_ms);

} // extern "C"
