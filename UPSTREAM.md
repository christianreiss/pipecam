# Linux media upstreaming status

This repository is prepared for submission to the Linux media subsystem as a
standalone V4L2 USB driver. The generated one-patch series is in
[`upstream/`](upstream/).

Status as of 2026-09-18: the source and submission artifacts pass every
hardware-independent gate listed below, and the camera has now been attached
and the revision re-tested on it — see
[Hardware gate](#hardware-gate-results-2026-09-18). Two things remain before
the patch can be mailed:

1. the debug-kernel and linux-next runtime testing that this host cannot
   perform (gates 8 and 9 below), and
2. the `Signed-off-by` line. Per
   [`Documentation/process/coding-assistants.rst`](https://docs.kernel.org/process/coding-assistants.html)
   an AI assistant must never add one, so the generated patch deliberately
   carries none; `checkpatch.pl` reports exactly that one error. The commit
   carries the required `Assisted-by:` tag in the
   `AGENT_NAME:MODEL_VERSION [TOOL]` form that `checkpatch.pl` enforces:
   `Assisted-by: Claude:claude-opus-5 [sparse] [smatch] [coccinelle]`.
   Confirm the agent and model string before sending.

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

The checks below were run on 2026-09-14. `pipecam.c` changed on 2026-09-18
(stricter payload-header validation, see
[Hardware gate](#hardware-gate-results-2026-09-18)), so the rows marked
**re-run 2026-09-18** were repeated against the current source; the in-tree
rows still need repeating on the media tree before the patch is mailed, as
step 1 of the submission procedure already requires. "In tree" means the patch applied to the media `next` commit above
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

Not run: KASAN, fault-injection and runtime lockdep validation. The device is
now attached, but the stock Fedora kernel on this host has `CONFIG_KASAN`,
`CONFIG_FAULT_INJECTION`, `CONFIG_PROVE_LOCKING` and `CONFIG_DEBUG_ATOMIC_SLEEP`
all unset, so these need a debug kernel rather than hardware.

## Hardware gate results (2026-09-18)

The camera was attached on 2026-09-18 and this revision was tested on it:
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

Gates 1–7 pass on the revision in this repository. Gates 8 and 9 remain open and
are the reason the patch is not yet ready to mail.

One driver defect was found and fixed by this testing: the payload-header length
was validated only as `2 <= bHeaderLength <= packet length`, so a payload byte
misread as a header was accepted as a length to skip, silently shifting the rest
of the frame. The device always emits a 12-byte header, and the driver now
requires exactly that. The header-alignment assumption itself was re-confirmed
in the same run: byte 512 was a valid header length in all 133475 transfers
longer than 512 bytes.

Before sending, also:

10. Replace the "build-tested only" paragraph in the commit message with gates
    1–7 above, and add a `Tested-by` line identifying the Ruycllo A8 hardware
    and the USB topology.

## Submission procedure

1. Rebase the integration commit onto the latest media-committers `next` tree
   and repeat the checks above.
2. After reviewing the code personally, certify the DCO:
   `git commit --amend -s`. Keep the `Assisted-by:` tag; it must stay above
   the `Signed-off-by:` line. Note that `scripts/checkpatch.pl` mis-parses a
   patch given by a relative path under a directory named `upstream/`; pass an
   absolute path or feed it on stdin.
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
- [Linux media maintainer profile](https://docs.kernel.org/driver-api/media/maintainer-entry-profile.html)
- [Kernel licensing rules](https://docs.kernel.org/process/license-rules.html)
- [Sparse](https://sparse.docs.kernel.org/en/latest/)
- [Coccinelle](https://docs.kernel.org/dev-tools/coccinelle.html)
