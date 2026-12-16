# TCP.md — debug server protocol

The TCP debug server is the only sanctioned debugging interface. If a piece of
state isn't observable over TCP, extend `runner/src/debug_server.c` — never work
around it with printf.

## Ports

- Native runtime: **127.0.0.1:4380**
- Oracle (CeDImu, in-process): **127.0.0.1:4381** (native, +1)

Configurable per build; native and oracle are separate listeners so a single
client can diff them. The server and every ring exist only in development
builds (`CDIRECOMP_DEVELOPMENT=ON`, the default); player/release builds have
neither (docs/BUILDING.md, Build profiles).

Both harnesses accept startup `--stop-frame N`, which parks immediately after
publishing field N for deterministic frame-domain comparison. Like
`--stop-seq`, this is a free-run startup boundary, never a lockstep command.

## Transport

- TCP localhost, line-based, one command per line terminated by `\n`.
- JSON request preferred: `{"cmd":"get_frame","frame":1234,"id":7}`; bare
  commands accepted for the simplest cases (`ping\n`). One client at a time.
- Single-line JSON response: `{"ok":true,...}` / `{"ok":false,"error":"..."}`.

## Always-on ring buffer

`debug_server.c` records a frame snapshot every frame into a 36000-entry ring
(~10 min @ 60 Hz). All retroactive inspection reads from this ring — you never
arm capture at probe time. Per frame (target shape; being filled in as the
runtime grows, MC-CDI-015):

- SCC68070 registers (D0-D7, A0-A7, SR, PC, USP)
- MCD212 plane A/B + region control state, display status
- CDIC state (current sector, audio status, IRQ flags)
- SLAVE input report
- A system-RAM snapshot + last recompiled function name
- OS-9 call counter / last service

## Command surface

**Live now** (shared nonblocking transport, polled on the machine owner thread):

```
ping                 -> {ok,pong}
status               -> {ok,insns,blocks,interp,frame,pc,halted,held,input,miss_count,miss_last,irq_pending,main_resets,...}
pause                -> {ok,pause_requested,seq}  freeze CPU at next already-recorded trace entry
resume               -> {ok,resume_requested}  resume a dedicated pause; fatal holds reject it
runtime_quit         -> {ok,quit_requested}  request normal player shutdown
capture path         -> {ok} JSON path argument; save the actual composed SDL backbuffer as PNG (recomp-presentation-core encoder)
audio_delivery       -> {ok,open,core,source_hz,device_hz,fill_ms,correction,pushed_frames,pulled_frames,underrun_events,overflow_drops,silence_frames} recomp-audio-core host delivery of the 37.8 kHz CD-i PCM
video_state          -> {ok,csr1r,csr2r,csr1w,csr2w,dcr1,dcr2,ddr1,ddr2,vsr1,vsr2,dcp1,dcp2,cursor_x,cursor_y,cursor_enabled,cursor_pattern,...}
video_frame          -> {ok,width,height,generation,argb_fnv1a}
frame_hashes [from,count] -> {ok,total,records:[{frame,width,height,argb_fnv1a,mcd_count,mcd_fnv1a}...]} completed-frame ring
video_scanline y     -> {ok,width,height,generation,y,argb}  side-effect-free ARGB8888 row
screenshot --path p  -> client-side BMP/PPM from video_scanline after an immediate one-observer pause
get_registers        -> {ok,pc,sr,usp,d0..d7,a0..a7}
read_mem  addr[,len] -> {ok,addr,bytes:"HEX.."}  side-effect-free (RAM/ROM; "--" for MMIO)
trace     [count]    -> {ok,total,records:[{seq,pc,sr,a7}..]}  block-trace ring tail
set_input mask[,dx,dy] -> {ok,input,pending_dx,pending_dy}  dev-only state/motion; timed IKAT consumes it
emu_ikat_state       -> {ok,input,pointer_ns,cursor_packets,out_remaining,regs}
ikat_events          -> {ok,total,events:[{seq,trace_seq,pc,frame,cycles,type,channel,data}...]}
ciap_events          -> {ok,total,oldest,events:[{seq,trace_seq,pc,frame,cycles,offset,size,write,value}...]}
ciap_state           -> {ok,drive_lba,last_lba,file,channel,submode,coding,selected,running,waiting_ack,bman,isr,ier,ccr,apcr,astat,channel_mask,armed,q_reporting,selection_active,prime_pending,data_deliveries,locator_deliveries,held_ticks}
native_state         -> {ok,compiled,active,bindings,invalidations,dispatches,identity_rejections}
native_events [from,count] -> {ok,total,oldest,events:[{seq,trace_seq,frame,cycles,epoch,pc,base,size,module,type}...]}
module_targets [from,count] -> {ok,total,dropped,targets:[{module,offset,base,epoch,frame,trace_seq,hits,sha256}...]}
stores addr[,from,count,before] -> {ok,addr,total,oldest,next,records:[{store,seq,frame,pc,addr,val,size}...]}
stop_frame frame     -> {ok,frame}  stop at a future completed field while retaining normal pacing
disc_state           -> {ok,present,sectors,track_mode}
mount_disc path      -> {ok,present,sectors,track_mode}  validates/mounts real CUE/BIN media
eject_disc           -> {ok,present,sectors,track_mode}
dispatch_miss_info   -> {ok,count,last_addr,last_frame,unique:[..]}
quit                 -> {ok,bye}  closes the connection
```

**Planned** (MC-CDI-015, grow as the runtime grows):

```
write_mem         get_frame / frame_range / frame_timeseries
pause / continue / run_frames N      os9_call_log     sector_log
mcd212_state      cdic_state
frame_diff        memory_diff        first_divergence  framebuf_diff
```

Reverse-debugger tiers (per-store / per-block / per-call attribution,
breakpoints, watchpoints, RAM reconstruction) follow the nesrecomp/Genesis
`rdb_*` design once the basic surface is up.

`native_events` types are 1=bind, 2=invalidate, 3=identity rejection. `module`
is the generated manifest index; unmatched candidates use UINT32_MAX.
`module_targets` is a bounded set of uncovered executed entries, identified
at execution time by immutable image hash and offset. It survives address
reuse by another overlay. Pagination uses `from` as the set index (not trace
sequence). A nonzero `dropped` means incomplete evidence and must prevent
offline seed export. `tools/collect_module_seeds.py` writes SHA-bound seeds.

Forward `stores` pagination uses its `next` cursor and reports evictions;
`before` and `from` are mutually exclusive. `stop_frame` is a TCP arm for a
future frame, distinct from the startup free-run switch. A TCP pause or
`stop_frame` parks resumably. Poll `status` until `paused=1,pending=0` and the
frame/instruction counts are stable before observing the scene. `resume` is
applied when status reports `paused=0`. `faulted=1` identifies a fatal hold
that cannot resume. `CDI_START_PAUSED=1` requests a dedicated startup pause.

## Oracle (CeDImu) — live

`oracle/cdi_oracle.cpp` links the wxWidgets-free CeDImu core and serves the SAME
surface on **:4381**: `ping status get_registers read_mem trace
dispatch_miss_info quit` (status carries `"oracle":true`; `dispatch_miss_info` is
always 0 — an interpreter never misses). Both sides capture one trace entry per
executed instruction, so the PC streams are index-alignable and
`tools/first_divergence.py` pages both from seq 0 to find the first mismatch.
`set_input` is deterministic development instrumentation, separate from the SDL
player frontend. Optional signed `dx`/`dy` values enter the same accumulated
relative-motion ABI. Both frontends feed the timed IKAT protocol path; neither
may inject guest RAM or bypass the IKAT IMR.
The mirrored `video_state` and `video_frame` queries expose device registers and
a canonical framebuffer hash without screenshots or side-channel logs. Media
mutation commands are native-only player-development controls; their guest-
visible effects still occur through the timed IKAT channel-D model.

Build (needs the mingw64 cmake — the devkitPro cmake on PATH mangles Windows
paths; see docs/ARCHITECTURE.md):

```
C:/msys64/mingw64/bin/cmake.exe -S oracle -B build/oracle -G Ninja -DCMAKE_BUILD_TYPE=Release
C:/msys64/mingw64/bin/cmake.exe --build build/oracle -j
build/oracle/CdiOracle.exe bios/cdi490a.rom --steps 100000 --hold
```

## Adding a command

1. Add a handler in `runner/src/debug_server.c`; register it in the dispatch
   table.
2. Mirror it on the oracle side if it inspects emulator-internal state.
3. Document it here. Never add a side-channel log instead.
