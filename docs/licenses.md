# webRTC's licences

The `webRTC` binary statically links about forty projects. The package must name
each one and ship its licence. This page explains how that inventory is kept.

## Files

| File | Content |
|---|---|
| `build/webrtc/licenses.txt` | the inventory: one line per Bazel dependency |
| `build/webrtc/licenses/<name>/` | the licence texts |
| `build/webrtc/components.tsv` | versions and origins, for the SBOM |
| `build/webrtc/reference/<arch>/` | the reviewed dependency list of each architecture |
| `debian/copyright` | one entry per component |

The package installs the texts in
`/usr/share/doc/cuttlefish-virtuallte/webrtc-licenses/`.

## When webRTC is rebuilt

After a change of patches, lockfile or Cuttlefish version:

```
scripts/build-webrtc.sh <arch>
scripts/webrtc-licenses.sh <arch>
```

If the second command succeeds, there is nothing to do. Otherwise:

- **New dependency:** add it to `licenses.txt`, run the script with `--update`,
  and add its entry to `debian/copyright`. If nothing of it ends up in the
  binary, mark it `excluded` with the reason.
- **Changed text:** run with `--update`, review the difference and correct
  `debian/copyright`.
- **Removed dependency:** remove its line, its texts and its entry.
- **`NEW-ARCH INVENTORY`:** this architecture has no reference yet. Review
  `out/webrtc/<arch>/licenses/reference/`, then run with `--update`.

Commit these files together. The script needs the Bazel cache of the build.

The package build fails if a component has no entry or text, or if lintian finds
an embedded library that the inventory does not name.

## SBOM

The package contains an SPDX 2.3 document, `sbom.spdx.json`, also written next to
the `.deb`. `scripts/sbom.py` generates it from the files above, and
`scripts/check-package.sh` checks it.

## NVIDIA

No proprietary NVIDIA component is compiled in or shipped. The CUDA declarations
come from nv-codec-headers (MIT), and the driver's libraries are loaded at run
time if the host has them. No dependency under an NVIDIA proprietary licence may
enter the inventory.
