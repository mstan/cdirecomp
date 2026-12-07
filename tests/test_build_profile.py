#!/usr/bin/env python3
"""Player objects contain no debug listener, ring or hold; development objects keep them.

Inputs are the same engine sources compiled once per CDIRECOMP_DEVELOPMENT
profile (runner/CMakeLists.txt, CdiProfile_development / CdiProfile_player).
"""
from __future__ import annotations

import argparse
import subprocess
import sys

# Defined or referenced only by the development surface: the TCP server, the
# rings and the holds that keep them queryable.
DEVELOPMENT_ONLY = {
    "diag_server_create", "diag_server_poll", "diag_server_raw_handler",
    "debug_server_init", "debug_server_poll", "debug_server_quit_requested",
    "debug_ring_capture_frame", "debug_frame_hold_check", "debug_trace_mcd_event",
    "debug_trace_store", "debug_trace_sequence", "debug_trace_point",
    "debug_record_irq_raise", "debug_record_indirect_target", "debug_peek8",
    "cdi_fault_hold", "g_hold_on_fault", "g_stop_seq", "g_stop_frame",
    "g_debug_native_observation_epoch", "debug_board_job_allowed",
    "cdic_debug_events", "slave_debug_events", "cdi_native_events",
    "cdi_native_targets", "cdi_native_record_target",
    "mcd212_video_debug_plane_row", "mcd212_video_debug_verdict_row",
    "s_trace_ring", "s_store_ring", "s_frame_ring", "s_irq_ring", "s_fb_hash",
}
# Socket API a listener needs; absent from player objects on every platform.
LISTENER = {"socket", "bind", "listen", "accept", "WSAStartup"}
# Kept in every build: interrupt safepoint, counted fallback, fault report and
# the per-field mod hook.
ALWAYS = {
    "debug_trace_block", "debug_trace_interp", "debug_interpreted_instructions",
    "debug_dump_fault_trail", "g_fallback_reason", "cdi_mod_frame",
}


def symbols(nm: str, objects: list[str]) -> set[str]:
    output = subprocess.run([nm, *objects], check=True, text=True,
                            stdout=subprocess.PIPE).stdout
    names = set()
    for line in output.splitlines():
        parts = line.split()
        # Global symbols of any kind plus local data (the static rings). Local
        # text is skipped: an unoptimized build may emit a used static inline.
        if len(parts) >= 2 and len(parts[-2]) == 1 and (
                parts[-2].isupper() or parts[-2] in "bdgsr"):
            name = parts[-1]
            # PE/COFF prefixes and decorated imports (__imp_listen, _listen@16).
            name = name.removeprefix("__imp_").lstrip("_").split("@")[0]
            names.add(name.split(".")[0])
    return names


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--nm", required=True)
    parser.add_argument("--development", nargs="+", required=True)
    parser.add_argument("--player", nargs="+", required=True)
    args = parser.parse_args()
    development = symbols(args.nm, args.development)
    player = symbols(args.nm, args.player)
    failures = []
    leaked = sorted((DEVELOPMENT_ONLY | LISTENER) & player)
    if leaked:
        failures.append(f"player objects contain development symbols: {leaked}")
    missing = sorted(DEVELOPMENT_ONLY - development)
    if missing:
        failures.append(f"development objects lost diagnostics: {missing}")
    for profile, names in (("player", player), ("development", development)):
        absent = sorted(ALWAYS - names)
        if absent:
            failures.append(f"{profile} objects lost always-present symbols: {absent}")
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print(f"PASS: player objects have no listener/ring/hold symbols "
          f"({len(DEVELOPMENT_ONLY | LISTENER)} checked); development objects keep "
          f"{len(DEVELOPMENT_ONLY)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
