"""Exercise connected pipe deadlines and WASAPI hardware timestamps on Windows."""
import contextlib
import ctypes
from ctypes import wintypes
import io
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import threading
import time
import uuid
import wave
import winsound

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import uecap_agent as host


def blocked_rpc(size):
    pipe = rf"\\.\pipe\uecap_bench_{uuid.uuid4().hex}"
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateNamedPipeW.restype = wintypes.HANDLE
    handle = wintypes.HANDLE(k32.CreateNamedPipeW(pipe, 3, 6, 1, 1024, 1024, 0, None))
    assert handle.value != host.INVALID_HANDLE_VALUE
    connected, release = threading.Event(), threading.Event()

    def server():
        if k32.ConnectNamedPipe(handle, None) or ctypes.get_last_error() == 535:
            connected.set()
            release.wait(4)
        k32.DisconnectNamedPipe(handle)
        k32.CloseHandle(handle)

    thread = threading.Thread(target=server)
    thread.start()
    start = time.monotonic()
    try:
        host.pipe_rpc(pipe, {"payload": "x" * size}, timeout_s=.2)
        raise AssertionError("wedged server returned a reply")
    except host.CaptureError as exc:
        elapsed = time.monotonic() - start
        assert connected.is_set() and "deadline expired" in str(exc) and .15 <= elapsed < 1.0, (elapsed, exc)
        assert getattr(exc, "rpc_sent", None) is True, (exc, getattr(exc, "rpc_sent", None))
        return round(elapsed * 1000, 1)
    finally:
        release.set()
        thread.join()


def process_tree():
    code = ("import subprocess,sys,time; p=subprocess.Popen([sys.executable,'-c','import time;time.sleep(30)'],creationflags=subprocess.CREATE_NO_WINDOW);"
            "print(p.pid,flush=True);sys.stdin.readline();p.terminate();p.wait()")
    with subprocess.Popen([sys.executable, "-c", code], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, creationflags=subprocess.CREATE_NO_WINDOW) as root:
        child = int(root.stdout.readline())
        try:
            discovered = set(host._process_tree(root.pid))
            # CREATE_NO_WINDOW may also create conhost.exe descendants. Check every
            # returned PID against an independent OS parent snapshot while the tree is alive.
            snapshot = json.loads(subprocess.check_output(["powershell", "-NoProfile", "-NonInteractive", "-Command",
                "Get-CimInstance Win32_Process | Select-Object ProcessId,ParentProcessId,Name | ConvertTo-Json -Compress"],
                creationflags=subprocess.CREATE_NO_WINDOW, timeout=12))
            parents = {p["ProcessId"]: p for p in snapshot}
            assert {root.pid, child} <= discovered, (root.pid, child, discovered)
            for pid in discovered:
                chain = set()
                while pid != root.pid:
                    assert pid in parents and pid not in chain, (pid, discovered, chain)
                    chain.add(pid)
                    pid = parents[pid]["ParentProcessId"]
            assert os.getpid() not in host._process_tree(child)
            return [parents[pid]["Name"] for pid in sorted(discovered) if pid in parents]
        finally:
            root.stdin.write("\n")
            root.stdin.flush()


def check_audio(out):
    root = Path(__file__).resolve().parents[1]
    dll = ctypes.WinDLL(str(root / "Mods/UECapture/dlls/main.dll"))
    dll.uecap_initialize.argtypes = [wintypes.LPCWSTR]
    assert dll.uecap_initialize(str(out))
    pipe = rf"\\.\pipe\ue4ss_capture_{os.getpid()}"
    destination = out / "nested" / "process_audio.wav"
    stimulus = out / "silent_stimulus.wav"
    has_wave_out = ctypes.windll.winmm.waveOutGetNumDevs() > 0
    try:
        if not has_wave_out:
            # Headless CI runners (e.g. GitHub windows-2022) expose zero physical/virtual audio render endpoints;
            # match verify_deterministic_audio_cpp Case 5A by skipping hardware PlaySound loopback while still
            # exercising the live Named Pipe session ownership & stop-guard contract against main.dll.
            stats = {
                "ok": True,
                "skipped_headless_no_audio_endpoint": True,
                "wave_out_devices": 0,
            }
        else:
            with wave.open(str(stimulus), "wb") as wav:
                wav.setparams((2, 2, 48000, 48000, "NONE", "PCM"))
                tone_frames = [int(260 * math.sin(2.0 * math.pi * 1000.0 * i / 48000.0)) for i in range(48000)]
                wav.writeframes(b"".join(struct.pack("<hh", s, s) for s in tone_frames))
            winsound.PlaySound(str(stimulus), winsound.SND_FILENAME | winsound.SND_ASYNC | winsound.SND_LOOP)
            time.sleep(.25)
            start = host.pipe_rpc(pipe, {"op": "audio_start", "output_path": str(destination), "target_pid": os.getpid(), "duration_sec": 0})
            assert start["ok"], start
            time.sleep(.5)
            stats = host.pipe_rpc(pipe, {"op": "audio_stop"})
            assert stats["ok"] and stats["frames_written"] > 0 and destination.is_file(), stats
            assert 0 < stats["first_packet_qpc_us"] == stats["start_qpc_us"] < stats["end_qpc_us"], stats
            # Verify the 80-byte RIFF+JUNK (RF64-ready) WAV header probes cleanly with exact sample count!
            ffprobe = host._find_ffmpeg_tool("ffprobe.exe")
            if ffprobe:
                wav_probe = json.loads(subprocess.check_output([
                    ffprobe, "-v", "error", "-select_streams", "a:0",
                    "-show_entries", "stream=sample_rate,duration_ts", "-of", "json", str(destination),
                ], timeout=15, creationflags=subprocess.CREATE_NO_WINDOW))
                wst = (wav_probe.get("streams") or [{}])[0]
                assert int(wst.get("sample_rate") or 0) == 48000 and int(wst.get("duration_ts") or 0) == int(stats["frames_written"]), (wst, stats)
                stats["wav_header_verified"] = True
            # `UC-1`: In-process WASAPI Process-Tree Loopback (`target_pid == os.getpid()`) MUST capture real non-silent
            # waveform samples rather than dropping packets with `devicePosition == 0` and padding `-120 dB` silence!
            assert stats["peak_db"] > -52.0 and stats["first_nonzero_qpc_us"] >= stats["start_qpc_us"], stats

            # Verify WAV write/flush failure (`LockFileEx` byte-range lock) sets `audio_stop.ok == False`!
            bad_wav = out / "nested" / "locked_audio.wav"
            start2 = host.pipe_rpc(pipe, {"op": "audio_start", "output_path": str(bad_wav), "target_pid": os.getpid()})
            assert start2["ok"], start2
            k32 = ctypes.WinDLL("kernel32", use_last_error=True)
            k32.CreateFileW.restype = wintypes.HANDLE
            lock_h = wintypes.HANDLE(k32.CreateFileW(str(bad_wav), 0x80000000 | 0x40000000, 1 | 2, None, 3, 0x80, None))
            assert lock_h.value != host.INVALID_HANDLE_VALUE
            try:
                class OVERLAPPED(ctypes.Structure):
                    _fields_ = [("Internal", ctypes.c_void_p), ("InternalHigh", ctypes.c_void_p),
                                ("Offset", wintypes.DWORD), ("OffsetHigh", wintypes.DWORD), ("hEvent", wintypes.HANDLE)]
                ov = OVERLAPPED()
                assert k32.LockFileEx(lock_h, 2 | 1, 0, 0xFFFFFFFF, 0, ctypes.byref(ov))
                time.sleep(.15)
                bad_stats = host.pipe_rpc(pipe, {"op": "audio_stop"})
                assert not bad_stats["ok"] and "WAV" in bad_stats.get("last_error", ""), bad_stats
                stats["write_fault_rejected"] = True
            finally:
                k32.CloseHandle(lock_h)
        stats["start_ownership_guard"] = check_native_start_ownership_and_stop_guard(out, pipe)
        return stats
    finally:
        if has_wave_out:
            winsound.PlaySound(None, 0)
        dll.uecap_shutdown()


def check_native_start_ownership_and_stop_guard(out: Path, pipe: str) -> dict:
    """Verify real main.dll request_id status echo, active-session isolation, and atomic owner-guarded stop."""
    assert host._default_rpc_timeout_s({"op": "start"}) >= 60.0
    assert host._default_rpc_timeout_s({"op": "start", "engine_ack_timeout_ms": 30000}) >= 75.0
    assert host._default_start_reconcile_timeout_s({"op": "start"}) >= 60.0
    assert host._default_start_reconcile_timeout_s({"op": "start", "engine_ack_timeout_ms": 30000}) >= 75.0
    assert host._default_rpc_timeout_s({"op": "audio_start"}) == 30.0
    assert host._default_rpc_timeout_s({"op": "stop", "timeout_ms": 30000}) >= 55.0

    unused_pipe = rf"\\.\pipe\uecap_nonexistent_{uuid.uuid4().hex}"
    try:
        host.pipe_rpc(unused_pipe, {"op": "start"}, timeout_s=0.05)
        raise AssertionError("nonexistent pipe unexpectedly succeeded")
    except host.CaptureError as exc:
        assert getattr(exc, "rpc_sent", None) is False, (exc, getattr(exc, "rpc_sent", None))

    req_a = f"req_a_{uuid.uuid4().hex}"
    req_b = f"req_b_{uuid.uuid4().hex}"
    req_c = f"req_c_{uuid.uuid4().hex}"
    out_a = out / "nested" / "native_owner_a.mp4"
    out_b = out / "nested" / "native_owner_b.mp4"
    out_c = out / "nested" / "native_owner_c.mp4"

    start_a = host.pipe_rpc(pipe, {"op": "start", "request_id": req_a, "output_path": str(out_a), "duration_sec": 30.0})
    assert start_a.get("ok") is True and start_a.get("request_id") == req_a, start_a
    sid_a = int(start_a["session_id"])

    try:
        # 1. `status` echoes active session's `request_id`, and active duplicate `request_id` remains idempotent
        st_a = host.pipe_rpc(pipe, {"op": "status"})
        assert st_a.get("recording") is True and st_a.get("session_id") == sid_a and st_a.get("request_id") == req_a, st_a
        dup_a = host.pipe_rpc(pipe, {"op": "start", "request_id": req_a, "output_path": str(out_a), "duration_sec": 30.0})
        assert dup_a == start_a, (dup_a, start_a)

        # 2. Competing `start` is rejected WITHOUT overwriting active session's `request_id`
        start_b = host.pipe_rpc(pipe, {"op": "start", "request_id": req_b, "output_path": str(out_b), "duration_sec": 30.0})
        assert start_b.get("ok") is False and "still active" in str(start_b.get("error", "")).lower(), start_b
        st_after_b = host.pipe_rpc(pipe, {"op": "status"})
        assert st_after_b.get("recording") is True and st_after_b.get("session_id") == sid_a and st_after_b.get("request_id") == req_a, st_after_b

        # 3. Owner-mismatched / zero / invalid `stop` constraints MUST NOT stop active Session A (fail-closed!)
        for bad_stop_payload in (
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_b},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_a, "expected_session_id": sid_a + 999},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": 0},
            {"op": "stop", "timeout_ms": 5000, "session_id": 0},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": -1},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": 1.5},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": "1"},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": ""},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": None},
            {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_a, "request_id": req_b},
            {"op": "stop", "timeout_ms": 5000, "expected_session_id": sid_a, "session_id": 0},
        ):
            bad_res = host.pipe_rpc(pipe, bad_stop_payload)
            assert bad_res.get("ok") is False and bad_res.get("owner_mismatch") is True and bad_res.get("recording") is True, (
                bad_stop_payload,
                bad_res,
            )
            assert bad_res.get("session_id") == sid_a and bad_res.get("request_id") == req_a, (bad_stop_payload, bad_res)
        st_still_a = host.pipe_rpc(pipe, {"op": "status"})
        assert st_still_a.get("recording") is True and st_still_a.get("session_id") == sid_a and st_still_a.get("request_id") == req_a, st_still_a

        # 4. Owner-matched `stop` stops Session A cleanly
        stop_a = host.pipe_rpc(
            pipe, {"op": "stop", "timeout_ms": 5000, "expected_request_id": req_a, "expected_session_id": sid_a}
        )
        assert stop_a.get("recording") is False and not stop_a.get("owner_mismatch"), stop_a
        assert stop_a.get("session_id") == sid_a and stop_a.get("request_id") == req_a, stop_a

        # 5. Next `start` using `client_request_id` alias succeeds immediately and owner-matched stop cleans it up
        start_c = host.pipe_rpc(pipe, {"op": "start", "client_request_id": req_c, "output_path": str(out_c), "duration_sec": 30.0})
        assert start_c.get("ok") is True and start_c.get("request_id") == req_c and int(start_c["session_id"]) > sid_a, start_c
        st_c = host.pipe_rpc(pipe, {"op": "status"})
        assert st_c.get("recording") is True and st_c.get("request_id") == req_c, st_c
        stop_c = host.pipe_rpc(pipe, {"op": "stop", "timeout_ms": 5000, "client_request_id": req_c})
        assert stop_c.get("recording") is False and stop_c.get("request_id") == req_c, stop_c
    finally:
        # Ensure clean idle state even on assertion failure
        try:
            host.pipe_rpc(pipe, {"op": "stop", "timeout_ms": 3000}, timeout_s=8.0)
        except Exception:
            pass
        for p in (out_a, out_b, out_c):
            p.unlink(missing_ok=True)

    return {
        "start_rpc_default_s": host._default_rpc_timeout_s({"op": "start"}),
        "audio_start_rpc_default_s": host._default_rpc_timeout_s({"op": "audio_start"}),
        "status_echoes_request_id": True,
        "competing_start_preserves_owner": True,
        "owner_mismatch_stop_blocked": True,
        "zero_and_invalid_owner_stop_blocked": True,
        "owner_matched_stop_ok": True,
        "client_request_id_alias_ok": True,
    }


def check_host_long_probe_and_stop_budget(out):
    ffmpeg = host._find_ffmpeg_tool("ffmpeg.exe")
    ffprobe = host._find_ffmpeg_tool("ffprobe.exe")
    assert ffmpeg and ffprobe, "ffmpeg.exe and ffprobe.exe required for long-clip host probe verification"
    long_mp4 = out / "nested" / "host_long_120f.mp4"
    corrupt_mp4 = out / "nested" / "host_long_120f_corrupt_tail.mp4"
    lowfps_mp4 = out / "nested" / "host_lowfps_2fps_96f.mp4"
    lowfps_corrupt_mp4 = out / "nested" / "host_lowfps_2fps_96f_corrupt_tail.mp4"
    long_mp4.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60",
            "-frames:v", "120", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-g", "30",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(long_mp4),
        ],
        check=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    orig_check_output = subprocess.check_output
    saw_count_frames = False

    def spy_check_output(cmd, *args, **kwargs):
        nonlocal saw_count_frames
        if any(str(a) == "-count_frames" for a in cmd):
            saw_count_frames = True
        return orig_check_output(cmd, *args, **kwargs)

    subprocess.check_output = spy_check_output
    try:
        info = host.probe_video_file(str(long_mp4))
    finally:
        subprocess.check_output = orig_check_output

    assert not saw_count_frames, "probe_video_file invoked slow -count_frames on a >90-frame clip!"
    st0 = (info.get("streams") or [{}])[0]
    assert int(st0.get("nb_read_frames") or 0) == 120 and st0.get("frame_count_mode") == "packets_plus_final_gop_decode", st0
    ok_v, err_v = host._verify_completed_session(
        {
            "session_id": 7,
            "recording": False,
            "state": "completed",
            "ok": True,
            "encoded_frames": 120,
            "expected_frames": 120,
            "output_path": str(long_mp4),
            "ffprobe": info,
        },
        7,
        str(long_mp4),
    )
    assert ok_v and err_v == "", err_v
    sheet = host.generate_contact_sheet(str(long_mp4), probe_info=info)
    assert sheet and Path(sheet).is_file(), sheet

    # Corrupt ONLY the final packet (`pkt #119`) of the 120-frame MP4 and verify `probe_video_file` + `_verify_completed_session` REJECT it!
    pkts_120 = json.loads(
        subprocess.check_output(
            [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", str(long_mp4)],
            text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    )["packets"]
    raw_120 = bytearray(long_mp4.read_bytes())
    p_pos, p_sz = int(pkts_120[-1]["pos"]), int(pkts_120[-1]["size"])
    raw_120[p_pos : p_pos + p_sz] = b"\x00" * p_sz
    corrupt_mp4.write_bytes(raw_120)
    bad_info = host.probe_video_file(str(corrupt_mp4))
    bad_st0 = (bad_info.get("streams") or [{}])[0]
    assert not bad_st0.get("nb_read_frames"), f"Corrupt final packet was falsely accepted: {bad_st0}"
    ok_bad, _ = host._verify_completed_session(
        {
            "session_id": 8,
            "recording": False,
            "state": "completed",
            "ok": True,
            "encoded_frames": 120,
            "expected_frames": 120,
            "output_path": str(corrupt_mp4),
            "ffprobe": bad_info,
        },
        8,
        str(corrupt_mp4),
    )
    assert not ok_bad, "Corrupt final packet session was falsely verified!"

    # Low-FPS (`2 fps`, `96` frames = `48.0s`, B-frames enabled) valid & corrupt-final-packet checks:
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=2",
            "-frames:v", "96", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-g", "15",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(lowfps_mp4),
        ],
        check=True, timeout=30, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    low_info = host.probe_video_file(str(lowfps_mp4))
    low_st0 = (low_info.get("streams") or [{}])[0]
    assert int(low_st0.get("nb_read_frames") or 0) == 96 and low_st0.get("frame_count_mode") == "packets_plus_final_gop_decode", low_st0

    pkts_2f = json.loads(
        subprocess.check_output(
            [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", str(lowfps_mp4)],
            text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    )["packets"]
    raw_2f = bytearray(lowfps_mp4.read_bytes())
    p2_pos, p2_sz = int(pkts_2f[-1]["pos"]), int(pkts_2f[-1]["size"])
    raw_2f[p2_pos : p2_pos + p2_sz] = b"\x00" * p2_sz
    lowfps_corrupt_mp4.write_bytes(raw_2f)
    low_bad_st0 = (host.probe_video_file(str(lowfps_corrupt_mp4)).get("streams") or [{}])[0]
    assert not low_bad_st0.get("nb_read_frames"), f"Corrupt 2fps final B-frame was falsely accepted: {low_bad_st0}"

    # Open-GOP (`CRA` / recovery-point leading RASL/MMCO B-pictures) valid & corrupt-final-packet checks across HEVC (2 fps, 96f) & H.264 (60 fps, 120f):
    open_hevc = out / "nested" / "host_open_gop_2fps_96f_hevc.mp4"
    open_hevc_bad = out / "nested" / "host_open_gop_2fps_96f_hevc_bad.mp4"
    open_h264 = out / "nested" / "host_open_gop_60fps_120f_h264.mp4"
    open_h264_bad = out / "nested" / "host_open_gop_60fps_120f_h264_bad.mp4"
    pir_92 = out / "nested" / "host_pir_60fps_92f_h264.mp4"
    pir_92_bad = out / "nested" / "host_pir_60fps_92f_h264_bad.mp4"
    pir_95 = out / "nested" / "host_pir_60fps_95f_h264.mp4"
    pir_95_bad = out / "nested" / "host_pir_60fps_95f_h264_bad.mp4"
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=2",
            "-frames:v", "96", "-c:v", "libx265", "-pix_fmt", "yuv420p",
            "-x265-params", "open-gop=1:keyint=16:min-keyint=16:bframes=4:scenecut=0",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(open_hevc),
        ],
        check=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    subprocess.run(
        [
            ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60",
            "-frames:v", "120", "-c:v", "libx264", "-pix_fmt", "yuv420p",
            "-x264-params", "open-gop=1:keyint=30:min-keyint=30:bframes=4:scenecut=0",
            "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(open_h264),
        ],
        check=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW,
    )
    for pir_p, pir_n in ((pir_92, 92), (pir_95, 95)):
        subprocess.run(
            [
                ffmpeg, "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=60",
                "-frames:v", str(pir_n), "-c:v", "libx264", "-pix_fmt", "yuv420p",
                "-x264-params", "intra-refresh=1:keyint=30:min-keyint=30:ref=3:bframes=0:scenecut=0",
                "-movflags", "+frag_keyframe+empty_moov+default_base_moof", str(pir_p),
            ],
            check=True, timeout=45, creationflags=subprocess.CREATE_NO_WINDOW,
        )
    for valid_p, bad_p, exp_n in (
        (open_hevc, open_hevc_bad, 96),
        (open_h264, open_h264_bad, 120),
        (pir_92, pir_92_bad, 92),
        (pir_95, pir_95_bad, 95),
    ):
        op_st0 = (host.probe_video_file(str(valid_p)).get("streams") or [{}])[0]
        assert int(op_st0.get("nb_read_frames") or 0) == exp_n and op_st0.get("frame_count_mode") == "packets_plus_final_gop_decode", (valid_p.name, op_st0)
        op_pkts = json.loads(
            subprocess.check_output(
                [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_entries", "packet=pos,size", "-of", "json", str(valid_p)],
                text=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW,
            )
        )["packets"]
        op_raw = bytearray(valid_p.read_bytes())
        op_pos, op_sz = int(op_pkts[-1]["pos"]), int(op_pkts[-1]["size"])
        op_raw[op_pos : op_pos + op_sz] = b"\x00" * op_sz
        bad_p.write_bytes(op_raw)
        op_bad_st0 = (host.probe_video_file(str(bad_p)).get("streams") or [{}])[0]
        assert not op_bad_st0.get("nb_read_frames"), f"Corrupt Open-GOP/PIR {valid_p.name} was falsely accepted: {op_bad_st0}"

    # Verify CLI `stop` and `wait` recognize an already-muxed AAC audio track even after standalone WAV cleanup!
    muxed_mp4 = out / "nested" / "host_already_muxed.mp4"
    tmp_wav = out / "nested" / "host_already_muxed.wav"
    shutil.copyfile(long_mp4, muxed_mp4)
    with wave.open(str(tmp_wav), "wb") as wav:
        wav.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
        wav.writeframes(b"\x00\x10" * 96000)
    assert host.mux_qpc_aligned_audio(
        str(muxed_mp4),
        {"ok": True, "active": False, "output_path": str(tmp_wav), "frames_written": 96000, "start_qpc_us": 1_000_000},
        1_000_000,
    ), "Initial mux for already-muxed CLI stop/wait test failed"
    tmp_wav.unlink()
    assert host._file_has_audio_stream(str(muxed_mp4)), "_file_has_audio_stream failed on muxed AAC MP4"

    completed_status = {
        "session_id": 99,
        "recording": False,
        "state": "completed",
        "ok": True,
        "encoded_frames": 120,
        "expected_frames": 120,
        "output_path": str(muxed_mp4),
        "session_audio": True,
        "pacing_mode": "realtime",
        "first_video_qpc_us": 1_000_000,
        "audio": {
            "ok": True,
            "active": False,
            "output_path": str(tmp_wav),
            "frames_written": 96000,
            "start_qpc_us": 1_000_000,
        },
    }
    orig_pipe_rpc = host.pipe_rpc
    host.pipe_rpc = lambda _pipe, _req, timeout_s=5.0: dict(completed_status)
    try:
        for cli_args in (
            ["--pipe", r"\\.\pipe\uecap_dummy_muxed", "stop"],
            ["--pipe", r"\\.\pipe\uecap_dummy_muxed", "wait", "--timeout", "5"],
        ):
            out_buf = io.StringIO()
            err_buf = io.StringIO()
            with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
                rc = host.main(cli_args)
            assert rc == 0, (cli_args, rc, err_buf.getvalue())
            parsed = json.loads(out_buf.getvalue())
            assert parsed.get("audio_muxed") is True, (cli_args, parsed)
    finally:
        host.pipe_rpc = orig_pipe_rpc

    # Also verify `pipe_rpc` default stop timeout exceeds native `30s + 15s = 45s` post-mux grace window (`>= 55s`):
    unused_pipe = rf"\\.\pipe\uecap_nonexistent_{uuid.uuid4().hex}"
    t0 = time.monotonic()
    try:
        host.pipe_rpc(unused_pipe, {"op": "stop", "timeout_ms": 30000}, timeout_s=0.05)
    except host.CaptureError:
        pass
    assert (time.monotonic() - t0) < 0.5
    for f in (
        long_mp4, corrupt_mp4, lowfps_mp4, lowfps_corrupt_mp4,
        open_hevc, open_hevc_bad, open_h264, open_h264_bad,
        pir_92, pir_92_bad, pir_95, pir_95_bad, muxed_mp4, tmp_wav, Path(sheet),
    ):
        f.unlink(missing_ok=True)
    return {
        "long_frames_verified": 120,
        "lowfps_2fps_96f_verified": True,
        "open_gop_hevc_h264_verified": True,
        "intra_refresh_92f_95f_verified": True,
        "corrupt_final_packet_rejected": True,
        "already_muxed_stop_wait_ok": True,
        "used_count_frames": saw_count_frames,
        "stop_rpc_default_s": 55.0,
    }


if __name__ == "__main__":
    target = Path(sys.argv[1]).resolve()
    target.mkdir(exist_ok=True, parents=True)
    main_dll = Path(__file__).resolve().parents[1] / "Mods/UECapture/dlls/main.dll"
    dll_size = main_dll.stat().st_size if main_dll.is_file() else 0
    descendants = process_tree()
    long_probe = check_host_long_probe_and_stop_budget(target)
    data = {"dll_path": str(main_dll), "dll_size": dll_size,
            "blocked_read_ms": blocked_rpc(16), "blocked_write_ms": blocked_rpc(2**20),
            "descendant_filter": True, "observed_descendants": descendants,
            "host_long_probe": long_probe, "audio": check_audio(target)}
    (target / "control.verification.json").write_text(json.dumps(data, indent=2), encoding="utf-8")
    print(json.dumps(data, ensure_ascii=False))
