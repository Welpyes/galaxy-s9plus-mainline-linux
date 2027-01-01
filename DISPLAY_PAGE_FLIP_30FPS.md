# Galaxy S9+ display: 30 FPS page-flip completion limit

## Status and scope

Investigation date: January 1, 2027. The approximately 30 FPS limit reproduces in a standalone atomic KMS test while the display vblank counter advances at approximately 60 Hz. This isolates the limit below Wavelight, Smithay, Wayland, and GPU rendering. Source inspection identifies late page-flip event arming as the likely mechanism.

The correction is integrated on `kernel-7.3` for build `#4`, with source commit `2d74e87` and release `7.3.11-star2lte-tty`. Offline display tests and the actual-kernel QEMU boot pass. Phone validation and restoring 60 FPS remain unproven. See the [build 4 packages and verification notes](docs/arch-linux-7.3.md#build-4-page-flip-completion-and-stable-kernel-release). The investigation and original candidate details below preserve the baseline evidence.

## Hardware and source baseline

- Device: Samsung Galaxy S9+ (`star2lte`), Exynos 9810.
- Installed kernel during testing: `7.3.11-star2lte-tty-dirty`.
- Display driver: `s9p-decon`, exposing DRM driver name `exynos`; MIPI command-mode panel with hardware TE triggering.
- GPU: Mali-G72 MC18, working Panfrost/Mesa rendering.
- Tested physical modes: 720 × 1480, 1080 × 2220, and 1440 × 2960, advertised at approximately 60 Hz.
- Confirmed port repository baseline: `e0ace694f988c6d66d94a41bc385d09f813b92dd` on `kernel-7.3`.
- Authoritative driver source: [src/gpu/drm/s9p/s9p-decon.c](src/gpu/drm/s9p/s9p-decon.c). Edit this copy for a persistent fix.
- Original driver SHA-256: `b465673020930f9133e50d3eea0c5f3291009884f35e8478964cf5322224dd22`.

The user confirmed this project built the installed kernel. Its matching configured Linux tree is `.build/k73/src/mainline`, with build output in `out/`. The authoritative driver and that assembled tree's driver were byte-identical during investigation. Both the build and running kernel report AArch64 GCC 16.2.0 and binutils 2.47.

The build scripts copy `src/` into `$BUILD/src/mainline`. Editing only the assembled `drivers/gpu/drm/s9p/s9p-decon.c` is temporary: a later `apply_drivers.sh` run can overwrite it. Follow [docs/02-building.md](docs/02-building.md) when integrating and rebuilding.

## Measured evidence

Wavelight instrumentation measured these steady-state medians; startup modesets are excluded from these timing costs:

| Measurement | Result |
| --- | --- |
| Composition | 574 µs |
| GPU fence wait | 897 µs |
| Atomic submission | 58 µs |
| Frame processing subtotal | 1.552 ms |
| Page-flip event delivery age | 86 µs |
| Completed flip interval | approximately 33.309 ms |
| Vblank sequence step | usually 2 |

These costs do not account for an extra 16.7 ms refresh interval. Earlier compositor scheduling changes improved submission latency but left the 30 FPS completion cadence unchanged.

An independent libseat/libdrm diagnostic allocated two CPU-filled XRGB8888 dumb buffers, alternated their `FB_ID` through `NONBLOCK | PAGE_FLIP_EVENT` atomic commits, and waited for each real completion before submitting the next flip. It initialized no EGL, GLES, Wayland server, or Smithay code. It saved and restored writable atomic state, retaining copies of property blobs.

```text
KMS_RESULT completed=90 elapsed_ns=2980365549 flips_hz=30.198 vblank_delta=179 vblank_elapsed_ns=2980401510
KMS_RESTORED saved atomic state
```

Steady intervals were approximately 33.3 ms, ioctl submission approximately 25 µs, and event delivery age approximately 60 µs. The diagnostic exited 0. The vblank sample includes boundaries outside the first-to-last logged event interval; inspect individual sequence steps when comparing runs.

This demonstrates a display-driver completion limit, rather than a missing Wayland protocol or Panfrost rendering limit. It does not establish that every application will render at 60 FPS after the driver is fixed.

## Event-ordering problem

Source line numbers below refer to the baseline driver above; use function names after editing.

| Source location | Current behavior |
| --- | --- |
| `s9p-decon.c:273`, `s9p_wait_shadow_idle()` | Polls the applicable shadow-request bits, with a 50 ms timeout. |
| `s9p-decon.c:297`, `s9p_decon_program_address()` | Stages the new DMA address and requests the TE-triggered update. |
| `s9p-decon.c:334`, `s9p_decon_irq()` | FRAME_START calls `drm_crtc_handle_vblank()` at line 354. |
| `s9p-decon.c:565`, `s9p_decon_pipe_update()` | Programs the address at line 579, then waits for its latch at line 594. |
| `s9p-decon.c:606` | Only after that wait, calls `drm_crtc_arm_vblank_event()`. |

The observed sequence is consistent with:

1. The worker stages framebuffer B while A is active.
2. A TE edge latches B. FRAME_START advances the DRM vblank counter.
3. The worker's latch poll finishes after that interrupt has been processed.
4. The worker arms a completion event for the following vblank.
5. Userspace receives completion one refresh after B became active, then submits its next frame. Repetition produces approximately one completed flip per two refreshes.

The matching Linux source explicitly describes this race in `.build/k73/src/mainline/drivers/gpu/drm/drm_vblank.c:1085–1117`. At line 1131, `drm_crtc_arm_vblank_event()` chooses `drm_crtc_accurate_vblank_count(crtc) + 1`. Its documentation also warns that blindly moving arming before the hardware write introduces the opposite race: an interrupt can precede the update.

`drm_crtc_send_vblank_event()` at line 1147 uses the most recently processed vblank sequence and timestamp. Completion therefore needs correct coordination with both the hardware latch and vblank accounting.

## Proposed correction

Tie completion to the FRAME_START that confirms the submitted address became active. Preserve the existing protection against reusing the old scanout buffer before hardware has latched its replacement.

A candidate design for address-changing flips is:

1. Record the pending event and expected target address under `drm.event_lock` before programming the new address. Transfer ownership from `crtc->state->event` exactly once.
2. Acquire and track any vblank reference required to keep completion interrupts enabled. Handle acquisition failure explicitly.
3. Program the new framebuffer and retain the synchronous latch check initially.
4. In FRAME_START, account for vblank with `drm_crtc_handle_vblank()` before sending the page-flip event.
5. Under `event_lock`, complete only when the relevant shadow-request bits are clear and the active IDMA shadow address equals this event's target address. The active address lives in the IDMA shadow bank, `IDMA_SHD_BANK + IDMA_IN_BASE_ADDR_Y`.
6. Clear the pending event and balance its vblank reference exactly once. An interrupt before programming must not complete the new event.
7. Keep the old framebuffer alive until latch is proven. If a latch times out, retain both old and target allocations: either may still be read by DMA, including a target that latches late.
8. Block further active updates after failure, including workers already accepted before failure. Allow a controlled disable path, but release retained buffers only after proving a safe permanent replacement is active or DMA has stopped.

The expected result is approximately one completion per refresh for alternating framebuffer addresses. The candidate leaves same-address commits on their existing event path; do not generalize its expected improvement to every commit type.

### Failure paths requiring care

- `s9p_decon_blank()` at lines 506–541 returns no success status. It can return early on timeout or deliberately preserve native scanout. Calling it does not prove DMA is quiescent.
- Panel display-off stops emission; it does not prove IDMA stopped reading memory.
- A shared deferred framebuffer-release slot can race with an IRQ or a later update. Release only references owned by the completed update.
- Balance pending-event ownership, vblank references, and framebuffer references across normal completion, timeouts, client disconnects, disable, modesets, and teardown. Avoid duplicate delivery and stale IRQ completion.
- The candidate conservatively retains references and can require reboot after failed recovery. This is a limitation, not complete error recovery.
- The existing enable callback at lines 453–489 ignores some latch errors. The candidate does not fix that baseline limitation; inspect it separately before claiming all modeset completion paths are correct.

Removing the latch wait alone can allow the compositor to redraw memory still used by scanout; the current driver comments describe visible tearing from that failure. Moving event arming before programming alone also races. Sending completion immediately after polling requires separate timestamp and IRQ-race proof. Do not fake compositor completions or weaken buffer ownership to increase a frame counter.

## Existing candidate and its validation

Wavelight commit `f02d966` contains a candidate patch and review notes:

- [Candidate patch](../../wavelightwc/packaging/kernel/s9p-decon-page-flip.patch).
- [Candidate notes](../../wavelightwc/packaging/kernel/README.md).

The patch paths target an assembled Linux tree (`drivers/gpu/drm/s9p/s9p-decon.c`), not this port project's `src/` layout. Review and integrate the intended changes into the authoritative source here rather than relying on a generated-tree-only edit.

Completed validation: independent source review, clean `git apply --check` against the matching assembled source, compilation with that configured kernel's saved AArch64 GCC command, and a focused Kbuild object build in an isolated copy. The object build explicitly set the existing `KERNELRELEASE` to avoid a slow copied-tree Git status scan. No patched kernel image has been installed or booted.

## Reproduction artifacts

Artifacts from the original test remain in the sibling Wavelight project:

- `../../wavelightwc/dist/hardware-usb-20270101/finalize-0.3.2/kms-cadence.c` — standalone diagnostic source.
- `../../wavelightwc/dist/hardware-usb-20270101/finalize-0.3.2/kms-cadence.log` — direct KMS results.
- `../../wavelightwc/dist/hardware-usb-20270101/finalize-0.3.2/timing-instrumented.log` — Wavelight trace.

These `dist/` artifacts are local, ignored files; preserve them separately if moving this handoff. The diagnostic source and binary also remained on the phone at `/home/welpyes/wavelight-usb-tests-20270101/finalize-0.3.2/` as `kms-cadence.c` and `atomic-flip-probe`.

From an active local phone TTY, with other graphics sessions stopped, the original diagnostic can be rebuilt and run with:

```sh
cd /home/welpyes/wavelight-usb-tests-20270101/finalize-0.3.2
cc -Wall -Wextra -Werror -O2 -I/usr/include/libdrm kms-cadence.c -o atomic-flip-probe -ldrm -lseat
LIBSEAT_BACKEND=logind timeout --signal=TERM --kill-after=5s 15s ./atomic-flip-probe /dev/dri/card2 90
```

`/dev/dri/card2` was the display device during testing; verify the device after reboot. An SSH or USB serial login alone does not provide an active local seat. The diagnostic runs as a normal user through libseat/logind. Preserve its complete log and confirm saved-state restoration.

## Validation before accepting the fix

1. Build from the authoritative port source with a distinct test version and preserve the known-good image. Follow the project's existing build and recovery instructions. Only use the wrapped boot image from `dist/uniloader/` when installing; the raw `boot.img` is not the validated boot path.
2. Rerun direct atomic flips first. After warmup, alternating buffers should normally complete around every 16.7 ms with vblank sequence increments of one, subject to scheduling jitter. Check timestamps and sequences rather than relying on an application's FPS label alone.
3. Run Wavelight with a continuously animated FIFO client. Confirm completion cadence improves and presentation timestamps remain tied to real hardware events.
4. Repeat 720 × 1480, 1080 × 2220, and 1440 × 2960. Inspect for tearing, stale frames, corruption, and latency; throughput alone is insufficient.
5. Repeat idle/redraw, client exit, same-address updates, modesets, VT pause/resume, touch and keyboard input, three-finger exit, and readable TTY restoration. Review kernel logs for vblank timeouts, warnings, reference errors, and faults.
6. Review timeout and disable behavior before claiming recovery works. Preserve both possible DMA sources until there is hardware proof that neither can be read; a dark panel is insufficient evidence.

Record the source commit, kernel release, boot-image checksum, mode, completion intervals, sequence steps, kernel logs, and visual observations. A clean compile is necessary but does not establish the hardware fix.
