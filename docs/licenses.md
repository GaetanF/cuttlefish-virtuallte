# webRTC's licences

`/usr/lib/cuttlefish-virtuallte/bin/webRTC` is upstream's webRTC with our
patches ([webrtc-patch.md](webrtc-patch.md)), built by upstream's Bazel,
which links most of its dependencies statically: the binary carries code of
about forty projects. The package must name each of them with its licence
and ship the texts those licences require. This page says where that
inventory lives and how to regenerate it when webRTC is rebuilt.

## What the repository records

| File | What |
|---|---|
| `build/webrtc/licenses.txt` | the inventory: one line per Bazel repository of webRTC's dependency graph, with the name of its texts, its kind, the names lintian gives it, and its DEP-5 licence (or why it is not in the binary) |
| `build/webrtc/licenses/<name>/` | the licence files of each component, as found in its sources (kind `auto`), or written here when its sources have none (kind `manual`: `llvm-runtime`, `nv-codec-headers`) |
| `build/webrtc/components.tsv` | for the SBOM: each repository of the inventory with its version (or commit), download location, checksum and where that comes from (the lockfile's registry `source.json`, or the `http_archive`, `git_repository` or `git_override` in upstream's `*.MODULE.bazel`), written by `scripts/webrtc-components.py` |
| `build/webrtc/reference/<arch>/` | the graph each architecture was reviewed with: `repos.txt` (its repositories) and `components.tsv`; arm64's exists, amd64's is written by its first reviewed run |
| `debian/copyright` | one `Files: build/webrtc/licenses/<name>/*` stanza per component, with its copyright holders and licence, and one `License:` paragraph per licence |

The package installs the texts in
`/usr/share/doc/cuttlefish-virtuallte/webrtc-licenses/<name>/`, uncompressed
(`debian/copyright` names them by path), with the inventory as
`inventory.txt`. Licences that Debian ships in `/usr/share/common-licenses`
(Apache-2.0, CC0-1.0) are referred to there; the others (BSD, Expat, ISC,
Zlib, FTL, IJG, libpng, pffft, the LLVM exception)
are in the component's directory, and the short ones are also written out
in `debian/copyright`.

Excluded repositories are in the graph but not in the binary: Bazel's own
tools, the LLVM toolchain's rules and program wrappers, and the system's
ALSA, which webRTC links dynamically (it is a package dependency).

## How the inventory is made

```
scripts/webrtc-licenses.sh <arm64|amd64> [--update]
```

It needs what `scripts/build-webrtc.sh <arch>` leaves: the patched tree
`out/webrtc/work-<arch>/src` and the Bazel cache volume
`cfvl-webrtc-bazel-cache`. In a throw-away container
(`cfvl-webrtc-licenses-<arch>`, no network) it runs:

1. `bazel cquery 'deps(//cuttlefish/host/frontend/webrtc:webRTC)'` with the
   build's options (`-c opt`, `--lockfile_mode=error`, so the pinned
   `MODULE.bazel.lock`), without the tools that only run during the build
   (`--notool_deps`); the graph is in `out/webrtc/<arch>/licenses/graph.txt`;
2. from it, every external repository with a source file in the graph
   (`repos.txt`, with the number of files), and for each, the licence files
   (`LICENSE*`, `COPYING*`, `NOTICE*`, `PATENTS*`, `README.ijg`, ...) in the
   directories of those files and every directory above them, and in a
   top-level `doc/`, `docs/` or `LICENSES/`.

Then it compares: a repository of the graph that `licenses.txt` does not
list, or one listed that left the graph, is an error; so are texts that
differ from `build/webrtc/licenses/`. `--update` copies the texts found
(`auto` components only; `manual` texts are never touched).

## When webRTC is rebuilt

After `scripts/build-webrtc.sh <arch>` with a new upstream commit, new
patches or a new lockfile:

1. `scripts/webrtc-licenses.sh <arch>`. No error: nothing to do.
2. A new repository: add its line to `build/webrtc/licenses.txt` (read its
   texts in `out/webrtc/<arch>/licenses/texts/<repo>/`; a header-only or
   build-only repository is still listed, as `excluded` with the reason, if
   nothing of it is in the binary), then `--update`, and add its stanza to
   `debian/copyright` (with a new `License:` paragraph if its licence is
   new).
3. Changed texts: `--update`, review `git diff build/webrtc/licenses`, and
   update the copyright holders or licence in `debian/copyright` if they
   changed.
4. A repository gone: remove its line, its texts and its stanza.
5. Commit the three together.

Both architectures build from the same lockfile, but the graph may differ
by architecture (assembly sources, for example): `licenses.txt` covers both,
and the check runs for each architecture rebuilt. Each architecture's graph
must also be exactly its own reference, `build/webrtc/reference/<arch>/`.
An architecture without one (the first run on it) is never a pass: the
script writes the graph found to `out/webrtc/<arch>/licenses/reference/`,
shows its difference with arm64's, and exits 3 ("NEW-ARCH INVENTORY"),
or 1 when it also found licence errors;
after review, `--update` commits it as that architecture's reference. The
current inventory was made from the arm64 graph.

## SBOM

The package ships an SPDX 2.3 JSON document,
`/usr/share/doc/cuttlefish-virtuallte/sbom.spdx.json` (uncompressed), and
`scripts/container-package.sh` copies it next to the `.deb` as
`cuttlefish-virtuallte_<version>_<arch>.spdx.json`, one per Debian release
and architecture. `debian/rules` writes it with `scripts/sbom.py generate`
from:

- the package (version, architecture, release) and its seven programs;
- our sources at the commit of `debian/source-revision`, upstream
  Cuttlefish at the pinned tag and commit (official URL), and the two
  webRTC patch series with each patch's SHA-256, from webRTC's
  `build-info.txt`;
- one package per line of `build/webrtc/licenses.txt`, with its licence
  (as an SPDX expression; `permissive`, `pffft` and `public-domain` as
  `LicenseRef-`, whose texts are `debian/copyright`'s paragraphs) and its
  version, origin and checksum from `build/webrtc/components.tsv`;
- the Abseil release in `third_party/abseil-cpp/` (version, SHA-256 of the
  tarball).

Relationships: the package `CONTAINS` its programs; webRTC
`GENERATED_FROM` upstream and the patch series, and `STATIC_LINK`s each
non-excluded repository; it `DYNAMIC_LINK`s the system ALSA; the other
excluded repositories are `BUILD_TOOL_OF` it; each of our programs is
`GENERATED_FROM` our sources, and `STATIC_LINK`s Abseil when its symbols
show it (the modem). The document is deterministic: its date is the
changelog's (`SOURCE_DATE_EPOCH`).

`scripts/webrtc-licenses.sh` writes `components.tsv` with the inventory
and checks it like the texts (`--update` copies it).

## The checks at packaging

- `scripts/check-package.sh` (run by `scripts/package.sh`): the shipped
  texts and inventory are the committed ones, and every non-excluded
  component has its `debian/copyright` stanza, with the inventory's licence,
  and its texts; the SBOM parses as SPDX 2.3 and has the document fields
  SPDX 2.3 requires (`spdxVersion`, `dataLicense`, `SPDXID`, `name`,
  `documentNamespace`, `creationInfo` with `created` and `creators`), and
  every package the package fields it requires (`SPDXID`, `name`,
  `downloadLocation`, `filesAnalyzed` consistent with the files given); its
  references resolve; the document DESCRIBES exactly the
  cuttlefish-virtuallte package; it lists every repository of the
  inventory (each contained one linked into webRTC, with a version),
  describes the package's version and architecture, links the modem's
  Abseil and names the source commit (`scripts/sbom.py check`, also run by
  `debian/rules`). Negative controls break each of those fields in a copy
  and require the check to fail.
- `scripts/container-package.sh`: lintian's `embedded-library` tags,
  overridden or not (`--show-overrides`), must all be names of the
  inventory's lintian column. A library lintian finds that the inventory
  does not name fails the build: find which repository it comes from and
  add the name to its line (or add the repository, as above). The
  overrides in `debian/cuttlefish-virtuallte.lintian-overrides` only say
  that these copies are expected; the inventory is what accounts for them.

## Notes

- NVIDIA: no NVIDIA proprietary component is compiled in or shipped; no
  legal review was made. Upstream v1.57.15 compiles the NVENC path against
  `cuda.h` of NVIDIA's CUDA runtime redistributable (`rules_cuda`, under the
  CUDA Toolkit EULA); the compatibility patch `patches/webrtc-compat/0001`
  takes the same declarations from nv-codec-headers' `dynlink_cuda.h`
  instead and removes `rules_cuda` and `@cuda` from the module graph
  ([webrtc-patch.md](webrtc-patch.md), "The compatibility patches").
  nv-codec-headers is under the MIT (Expat) notice: `nvEncodeAPI.h` is
  "Copyright (c) 2010-2023 NVIDIA Corporation", `dynlink_cuda.h`
  "Copyright (c) 2016" (FFmpeg's, no holder named), with the same notice,
  which `build/webrtc/licenses/nv-codec-headers/LICENSE` reproduces (with
  `nvEncodeAPI.h`'s own header, verbatim) and the package ships. NVIDIA's
  driver libraries (`libcuda.so.1`, `libnvidia-encode.so.1`) are opened
  with `dlopen` at run time when the host has them; they are neither linked
  nor shipped. Nothing under the CUDA EULA is built into or shipped with
  webRTC; this is a technical finding, not a legal opinion.
- `llvm-runtime`: upstream's toolchain links libc++, libc++abi, libunwind
  and the compiler-rt builtins of LLVM 19.1.7 statically. The LLVM release
  archive the toolchain downloads has no licence file; the text is written
  in `build/webrtc/licenses/llvm-runtime/`.
- The official `cuttlefish-base` package ships the same webRTC
  dependencies; this inventory does not rely on its copyright file.
