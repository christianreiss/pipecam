# Linux media upstreaming status

This repository is prepared for submission to the Linux media subsystem as a
standalone V4L2 USB driver. The generated one-patch series is in
[`upstream/`](upstream/).

Status as of 2026-12-22: the driver was simplified after a review (three
stream states instead of five, no private "present" flag, one lock round trip
per URB completion, one format handler) and now starts streaming without
queued buffers. The out-of-tree gates were rerun on this revision and pass;
see [Rerun on 2026-12-22](#rerun-on-2026-12-22). The in-tree gates in the
table below date from 2026-09-14 (`c848dcd`) and have to be repeated when the
patch is rebased (submission step 1). The previous revision passed hardware
gates 1 to 7 on 2026-09-18; see
[Hardware gate results](#hardware-gate-results-2026-09-18). Two more things
remain before the patch can be mailed:

1. the [mandatory hardware re-test](#mandatory-hardware-gate-before-sending) of
   this exact revision, including the debug-kernel and linux-next runs (gates 8
   and 9) that have never been done, and
2. the `Signed-off-by` line. Per
   [`Documentation/process/coding-assistants.rst`](https://docs.kernel.org/process/coding-assistants.html)
   an AI assistant must never add one, so the generated patch deliberately
   carries none; `checkpatch.pl` reports exactly that one error. The commit
   carries `Assisted-by: Claude:claude-opus-5 [sparse] [smatch] [coccinelle]`
   as disclosure; confirm the agent and model string before sending.
   Mainline as of 2026-12-22 no longer defines that tag:
   `coding-assistants.rst` defers to
   [`Documentation/process/generated-content.rst`](https://docs.kernel.org/process/generated-content.html),
   which asks for the same transparency in prose in the changelog: which
   tools were used, which portions of the content they affected, and how
   the result was tested. Write that paragraph into the final commit
   message.

## Target and design

The patch was generated against the media-committers `next` branch at:

```
b38d06ad1e13c32970d58039c154f009b81a3368  (7.3.0-rc1)
media: ipu6: Fix up missing IWYU issue
```

The driver is standalone rather than part of gspca. This is intentional:

- the device starts bulk streaming on altsetting 1, while its last altsetting
  is an unrelated isochronous path;
- altsetting 0 has no IN endpoint and is the device's stop mechanism;
- startup must propagate initial URB submission and completion failures before
  userspace is told that STREAMON succeeded; and
- packet framing and teardown require the explicitly validated lifecycle in
  `pipecam.c`.

Those requirements do not fit gspca's generic bulk-altsetting selection and
startup/error model without changing shared infrastructure for one device.

The upstream integration adds:

- `drivers/media/usb/pipecam/pipecam.c`;
- `drivers/media/usb/pipecam/{Kconfig,Makefile}`;
- the parent media USB Kconfig and Makefile entries; and
- a maintained `MAINTAINERS` entry for `linux-media@vger.kernel.org`.

It adds no new UAPI, firmware, device-tree binding, sysfs ABI, module parameter,
or userspace dependency. The source has a GPL-compatible SPDX identifier and a
copyright owner whose spelling matches the `From:` and `MAINTAINERS` lines.

`pipecam.c` in the patch is byte-identical to the file in this repository. The
out-of-tree build adds only `pipecam-compat.h` (force-included by the
`Makefile`) for helpers that are newer than the DKMS minimum kernel, currently
`kzalloc_obj()` from Linux 7.0.

## Verified gates

The checks below were run on 2026-09-14 against `c848dcd`. Rows marked
**re-run 2026-09-18** were repeated on `6a389a9`, after the stricter
payload-header validation. For the current revision see
[Rerun on 2026-12-22](#rerun-on-2026-12-22).
"In tree" means the patch applied to the media `next` commit above
and built from `drivers/media/usb/pipecam/`; "out of tree" means the DKMS
`Makefile` against the Fedora 43 `kernel-devel` headers.

| Gate | Result |
|---|---|
| `checkpatch.pl --strict --max-line-length=80` on the patch | **re-run 2026-09-18:** 0 warnings; 1 error: the intentionally absent `Signed-off-by`; 6 CamelCase checks on USB descriptor fields, suppressed in tree |
| `checkpatch.pl --strict -f` on `pipecam.c` and `pipecam-compat.h`, out of tree | **re-run 2026-09-18:** 0 errors, 0 warnings, 6 CamelCase checks on USB descriptor fields |
| `scripts/kernel-doc -none` | Clean; struct and enum kernel-doc parse |
| `git diff --check` on the commit | Pass |
| `git apply --check` on the pristine `next` commit | Pass |
| In tree, GCC 15.3, `allmodconfig`, `W=1`, module (`m`) | Pass; lockdep and `PROVE_LOCKING` enabled by `allmodconfig` |
| In tree, GCC, built-in (`y`) with `VIDEO_DEV=y` | Pass |
| In tree, Clang 21.1, `allmodconfig`, `W=1` (`CC=clang`, GNU ld) | Pass |
| In tree, `allnoconfig` | Symbol unset; directory build produces no object |
| In tree, 32-bit x86 (`i386_defconfig`, GCC, `W=1`) | Pass |
| In tree, big-endian powerpc64 (`ppc64_defconfig`, GCC 15 cross, `W=1`) | Pass; `CPU_BIG_ENDIAN=y` |
| In tree, `SMP=n`, `PREEMPT_NONE` (x86_64, `W=1`) | Pass |
| In tree, Sparse 0.6.5-rc1 (source build), `C=2 CF=-D__CHECK_ENDIAN__ W=1` | Pass |
| Out of tree, Sparse 0.6.5-rc1, `C=1 CF=-D__CHECK_ENDIAN__ W=1` | Pass |
| Out of tree, Smatch (source build), `C=1 -p=kernel W=1` | Pass |
| In tree, `make coccicheck MODE=report M=drivers/media/usb/pipecam` | No finding on `pipecam.c` |
| Out of tree, GCC `W=1` | **re-run 2026-09-18:** Pass |
| Out of tree, GCC `KCFLAGS=-W W=1` | **re-run 2026-09-18:** Pass |
| `checkincludes.pl` | **re-run 2026-09-18:** No duplicate includes |
| `checkstack.pl x86_64` | **re-run 2026-09-18:** No function reaches the reporting threshold |
| Out of tree on Fedora 7.1.13 and 7.1.10 | Pass |
| `pipecam-compat.h` with `kzalloc_obj` forcibly undefined (7.1.13) | Pass; the shim is exercised |
| DKMS 3.4.3 `add`/`build`/`install`/`remove` in isolated trees, both kernels | Clean; `MAKE[0]` resolves `${kernel_source_dir}` |
| DKMS minimum-version exclusion, `-k 6.12.0` | Refused with status 77 |
| Linux-next 20260911 (`68142f986`, 7.3.0-rc2), `allmodconfig`, GCC, `W=1` | Pass |
| Differential userspace harness, old vs new frame assembler (18 scripted scenarios plus 8000 fuzzed transfers, ASan/UBSan) | No regression; the only differences are the intended sequence-numbering and buffer-claiming changes |

Fedora's packaged Sparse 0.6.4 does not parse the current kernel tree
(`__typeof_unqual__`), so Sparse and Smatch were built from their current
source trees.

Not run: KASAN, fault-injection and runtime lockdep validation. The device was
attached on 2026-09-18, but the stock Fedora kernel on that host had `CONFIG_KASAN`,
`CONFIG_FAULT_INJECTION`, `CONFIG_PROVE_LOCKING` and `CONFIG_DEBUG_ATOMIC_SLEEP`
all unset, so these need a debug kernel rather than hardware.

### Rerun on 2026-12-22

These were repeated on the current revision, which combines the simplification
with the 12-byte payload-header check from 2026-09-18, out of tree against the Fedora 45
`kernel-devel` headers for 7.3.9-300.fc45 (GCC 16.2.1). No media tree was
available, so every "in tree" row above is open for this revision, as are
`kernel-doc` (not shipped in `kernel-devel`), Coccinelle, Clang, the 32-bit and
big-endian builds, the older Fedora kernels and the DKMS cycle.

| Gate | Result |
|---|---|
| Out of tree, GCC `W=1` | Pass |
| Out of tree, Sparse 0.6.5-rc1 (Fedora package), `C=2 CF=-D__CHECK_ENDIAN__ W=1` | Pass |
| Out of tree, Smatch 1.75 (Fedora package), `C=2 -p=kernel W=1` | Pass |
| `checkpatch.pl --strict -f` on `pipecam.c` and `pipecam-compat.h` | 0 errors, 0 warnings (CamelCase checks on USB descriptor fields only) |
| `checkpatch.pl --strict --max-line-length=80` on the patch, read from stdin | 0 warnings; 1 error: the intentionally absent `Signed-off-by` |
| Patch hunk against `pipecam.c` | Byte-identical; `git apply --numstat` parses the patch |
| Differential userspace harness, old vs new URB completion path, run on `10eca53` before the 12-byte header check was merged in (clean stream plus 8 fuzzed runs, 509464 operations, ASan/UBSan) | Identical buffers, sequence numbers and state; a planted bug is caught in every run |

`checkpatch.pl` switches to file mode when it is handed a patch that is
tracked in a git repository, and then reports two bogus whitespace errors on
this one; feed it the patch on stdin.

## Hardware gate results (2026-09-18)

The camera was attached on 2026-09-18 and revision `6a389a9` was tested on it:
Ruycllo A8, `3456:4321`, high speed on `xhci_hcd`, Fedora 43, kernel
7.1.13-100.fc43.x86_64 (`SMP=y`, `PREEMPT_LAZY=y`), `v4l-utils` 1.32.0. The
full measurements are tabulated in
[`README.md`](README.md#verification-performed).

| # | Gate | Result |
|---|---|---|
| 1 | Probe and node creation, no new kernel warnings | **Pass** — `dmesg` clean across every test below |
| 2 | `v4l2-compliance -s -f -d /dev/videoN` | **Pass** — 58 passed, 0 failed; 8 warnings, all intentional sequence gaps |
| 3 | MMAP, USERPTR, DMABUF and `read()` I/O | **Pass** — DMABUF via `--expbuf-device`: 59 passed, 0 failed |
| 4 | Repeated STREAMON/STREAMOFF and buffer-starvation recovery | **Pass** — 30 cycles, 0 failures; after 500 ms starvation the sequence gap covers the missed frame periods and the next delivered frame is whole, not torn |
| 5 | Simultaneous open/stream and a second process hammering STREAMOFF | **Pass** — 3000/3000 `STREAMOFF` and `REQBUFS` attempts got `EBUSY`; nothing leaked through |
| 6 | Unbind during active capture with fds open, then rebind | **Pass** — `DQBUF` → `EIO`, then `ENODEV`; no oops, WARN or leak; node returns and streams on rebind; `rmmod`/`insmod` cycles clean |
| 7 | Suspend/resume and USB reset during active capture | **Pass** — both give `DQBUF` → `EIO`, the node survives, and STREAMOFF/STREAMON recover a full frame; no "should not be sleeping" and no altsetting warnings |
| 8 | Debug builds: lockdep, KASAN, fault injection | **Not run** — the stock Fedora kernel on this host has `PROVE_LOCKING`, `DEBUG_ATOMIC_SLEEP`, `KASAN` and `FAULT_INJECTION` all unset. Needs a debug kernel. |
| 9 | linux-next runtime, with and without SMP/preemption | **Not run** — no suitable second test system available |

Gates 1–7 passed on `6a389a9`. The driver was simplified on 2026-12-22 (stream
state, disconnect, URB completion, buffer minimum) without the camera attached,
so these results do not certify the current revision.

One driver defect was found and fixed by this testing: the payload-header length
was validated only as `2 <= bHeaderLength <= packet length`, so a payload byte
misread as a header was accepted as a length to skip, silently shifting the rest
of the frame. The device always emits a 12-byte header, and the driver now
requires exactly that. The header-alignment assumption itself was re-confirmed
in the same run: byte 512 was a valid header length in all 133475 transfers
longer than 512 bytes.

## Mandatory hardware gate before sending

Do not mail the patch until the exact integrated media-tree build has passed all
of the following on the supported `3456:4321` device:

1. Boot or load the integrated `pipecam.ko`, and verify probe and node creation
   without new kernel warnings under lockdep/KASAN where practical.
2. Run `v4l2-compliance -s -f -d /dev/videoN`.
3. Exercise streaming with MMAP, USERPTR, DMABUF, and `read()` I/O.
4. Repeatedly run STREAMON/STREAMOFF, including buffer-starvation recovery;
   confirm that a buffer queued mid-frame is used for the *next* frame and that
   the V4L2 sequence gap covers exactly the frames dropped.
5. Run simultaneous open/stream attempts and a second process hammering
   STREAMOFF.
6. Unbind or unplug during active capture, with file descriptors still open;
   verify clean teardown, then rebind/replug and stream again.
7. Suspend and resume the system during active capture, and reset the device
   with `usbreset` during active capture; in both cases `DQBUF` must return
   `EIO`, the node must survive, and STREAMOFF/STREAMON must recover. Check
   `dmesg` for "should not be sleeping" or altsetting warnings around the
   resume.
8. Repeat the lifecycle tests on debug builds with lockdep, preemption and the
   applicable memory/locking diagnostics enabled; include slab/page allocation
   fault injection for probe and STREAMON allocation paths.
9. Runtime-test the latest linux-next build with and without SMP/preemption
   where suitable test systems are available.
10. Issue STREAMON with no buffer and with a single buffer queued: the stream
    must start, and frames without a buffer must show up as a sequence gap.
11. Confirm that `dmesg` shows no "clear_halt failed" warning on STREAMON.
12. Replace the testing paragraph in the commit message with what was actually
    run on the final revision, and add a `Tested-by` line identifying the
    Ruycllo A8 hardware and the USB topology.

The chroma order needs no further check: YUYV was confirmed against a saturated
target on 2026-09-18, see
[`README.md`](README.md#chroma-component-order).

## Submission procedure

1. Rebase the integration commit onto the latest media-committers `next` tree
   and repeat the checks above.
2. After reviewing the code personally, certify the DCO:
   `git commit --amend -s`. Keep the tool disclosure described above; a
   trailer such as `Assisted-by:` must stay above the `Signed-off-by:` line.
   Feed the patch to `scripts/checkpatch.pl` on stdin, see
   [Rerun on 2026-12-22](#rerun-on-2026-12-22).
3. Regenerate the patch with `git format-patch -1 --no-signature`.
4. Run `scripts/get_maintainer.pl` on the regenerated patch. At this baseline it
   selects Mauro Carvalho Chehab, the driver maintainer, `linux-media` and
   `linux-kernel`; include the other V4L2 reviewers listed for the media USB
   directory when sending.
5. Send the patch as plain-text email, not as an attachment, with replies kept
   on-list. Track Media CI and Patchwork results and address every substantive
   review comment in a versioned resend.
6. Test the patch in `linux-next` after acceptance and report regressions
   promptly.

Primary upstream requirements used for this audit:

- [Linux kernel patch submission checklist](https://docs.kernel.org/process/submit-checklist.html)
- [Submitting patches](https://docs.kernel.org/process/submitting-patches.html)
- [AI coding assistants](https://docs.kernel.org/process/coding-assistants.html)
- [Kernel guidelines for tool-generated content](https://docs.kernel.org/process/generated-content.html)
- [Linux media maintainer profile](https://docs.kernel.org/driver-api/media/maintainer-entry-profile.html)
- [Kernel licensing rules](https://docs.kernel.org/process/license-rules.html)
- [Sparse](https://sparse.docs.kernel.org/en/latest/)
- [Coccinelle](https://docs.kernel.org/dev-tools/coccinelle.html)
