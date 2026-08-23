# Linux media upstreaming status

This repository is prepared for submission to the Linux media subsystem as a
standalone V4L2 USB driver. The generated one-patch series is in
[`upstream/`](upstream/).

Status as of 2026-08-23: the source and submission artifacts pass every
hardware-independent gate below. A fresh hardware test on the exact integrated
media-tree build remains mandatory before the patch is mailed.

## Target and design

The patch was generated against the media-committers `next` branch at:

```
4900cad020c0580dfb1be27776ff10a4ef110cfa
media: ipu-bridge: check all DMI entries when overriding sensor rotation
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
copyright owner. The commit carries the developer's-certificate-of-origin
`Signed-off-by` line.

## Verified gates

The following checks passed against the target media tree:

| Gate | Result |
|---|---|
| `checkpatch.pl --strict --max-line-length=80` | 0 errors, warnings, or checks |
| Native GCC, `W=1`, module (`m`) | Pass |
| Native GCC, `W=1`, built-in (`y`) | Pass |
| Native GCC, `KCFLAGS=-W` | Pass |
| Clang, `W=1`, module (`m`) | Pass |
| Disabled (`n`) directory build | Pass; no driver object produced |
| `allmodconfig` | `CONFIG_USB_PIPECAM=m`; object builds cleanly |
| `allnoconfig` | Symbol unset; directory build is empty |
| Sparse, `C=1 CF=-D__CHECK_ENDIAN__ W=1` | Pass |
| Smatch, `C=1 CF=-D__CHECK_ENDIAN__ W=1` | Pass |
| Coccinelle report mode | Pass; no source finding |
| `checkincludes.pl` | No duplicate includes |
| `checkkconfigsymbols.py` | No finding |
| `checkstack.pl x86_64` | No large-stack finding |
| 32-bit x86 (`i386_defconfig`, GCC, `W=1`) | Pass |
| Big-endian powerpc64 (`ppc64_defconfig`, GCC, `W=1`) | Pass |
| SMP-off and preemptible configuration builds | Pass |
| Lockdep and kernel debug configuration build | Pass |
| Linux-next 20260821 (`903c1cf6dff9`, GCC, `W=1`) | Pass |
| Out-of-tree Fedora 7.1.9 build | Pass |
| DKMS 3.4.2 build on 7.1.9 | Pass |
| DKMS minimum-version exclusion on 6.9.8 | Pass; refused with status 77 |
| `git diff --check` | Pass |

Current Sparse and Smatch source builds were used because Fedora's packaged
versions do not parse the current kernel tree's `__typeof_unqual__` usage.

## Mandatory hardware gate before sending

The camera was not attached during this upstream-tree audit. Do not mail the
patch until the exact integrated media-tree build has passed all of the
following on the supported `3456:4321` device:

1. Boot or load the integrated `pipecam.ko`, and verify probe and node creation
   without new kernel warnings under lockdep/KASAN where practical.
2. Run `v4l2-compliance -s -f -d /dev/videoN`.
3. Exercise streaming with MMAP, USERPTR, DMABUF, and `read()` I/O.
4. Repeatedly run STREAMON/STREAMOFF, including buffer-starvation recovery.
5. Run simultaneous open/stream attempts and a second process hammering
   STREAMOFF.
6. Unbind or unplug during active capture, with file descriptors still open;
   verify clean teardown, then rebind/replug and stream again.
7. Repeat the lifecycle tests on debug builds with lockdep, preemption and the
   applicable memory/locking diagnostics enabled; include slab/page allocation
   fault injection for probe and STREAMON allocation paths.
8. Runtime-test the latest linux-next build with and without SMP/preemption
   where suitable test systems are available.
9. Add a detailed `Tested-by` line identifying the Ruycllo A8 hardware and
   tested USB topology to the submission response or next revision.

Historical testing of the out-of-tree driver passed the V4L2 compliance and
lifecycle tests, but that does not replace a fresh test of the integrated
upstream patch.

## Submission procedure

1. Rebase the integration commit onto the latest media-committers `next` tree
   and repeat the checks above.
2. Regenerate the patch with `git format-patch -1 --no-signature`.
3. Run `scripts/get_maintainer.pl` on the regenerated patch. At this baseline it
   selects Mauro Carvalho Chehab, Sakari Ailus, Jose Maria Martin, the driver
   maintainer, `linux-media`, and `linux-kernel`; include other relevant V4L2
   reviewers when sending.
4. Send the patch as plain-text email, not as an attachment, with replies kept
   on-list. Track Media CI and Patchwork results and address every substantive
   review comment in a versioned resend.
5. Test the patch in `linux-next` after acceptance and report regressions
   promptly.

Primary upstream requirements used for this audit:

- [Linux kernel patch submission checklist](https://docs.kernel.org/process/submit-checklist.html)
- [Submitting patches](https://docs.kernel.org/process/submitting-patches.html)
- [Linux media maintainer profile](https://docs.kernel.org/driver-api/media/maintainer-entry-profile.html)
- [Kernel licensing rules](https://docs.kernel.org/process/license-rules.html)
- [Sparse](https://sparse.docs.kernel.org/en/latest/)
- [Coccinelle](https://docs.kernel.org/dev-tools/coccinelle.html)
