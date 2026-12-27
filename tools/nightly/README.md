# Nightly `kicad-cli` releases

`.github/workflows/nightly.yml` builds the headless server of this fork — `kicad-cli` plus
the `_pcbnew`, `_eeschema` and `_cvpcb` kifaces (the targets fab_pcb's
`packages/kicad-patches` builds, plus cvpcb, which eeschema's ERC loads at run time) — for
Linux, macOS and Windows every night and publishes them as GitHub Releases of this
repository:

| Release | What it is |
|---|---|
| `nightly-<YYYYMMDD>-<sha10>` | one prerelease per build; pin to it. Kept for at least 90 days (`KEEP_DAYS`), see the contract below |
| `nightly` | rolling prerelease: the latest build of every platform under stable asset names |

The schedule fires from the default branch and builds `main`, the branch that carries the
API patch series fab_pcb pins. Every job checks out two things: the sources to build at the
workspace root, and `tools/nightly` of the commit the workflow file came from in
`nightly-tools/`, and only ever runs the scripts from the latter. So the workflow file has
to be on the default branch, but the ref being built can be anything, including a commit
from before this pipeline existed. A build is skipped when the rolling release already
carries `main`'s head for every platform, so an idle branch costs one short job a night. `workflow_dispatch` takes a `ref`,
a `force` flag and a `platforms` subset:

```bash
# publish a Linux build for a commit a consumer has pinned (any commit on any branch)
gh workflow run nightly.yml --repo TensorFleet/kicad --ref main \
  -f ref=<commit> -f force=true -f platforms=linux-x86_64
```

Intel Macs are not built since December 2026: Homebrew no longer publishes packages for them,
so their dependencies would compile from source for hours.

When GitHub has no `macos-15` runner free, `macos_arm64_archive` and `macos_arm64_sha256` take a
macos-arm64 archive built elsewhere for exactly the commit being published. The archive must be
on github.com/fabPlane, match the checksum and carry the commit in `kicad-cli/KICAD_COMMIT`.

## Consumer contract

fab_pcb's CI (and fabdesk) depend on these releases; the following is kept stable, and a
change to any of it is announced to the consumers first:

1. **Dated tags are `nightly-<YYYYMMDD>-<sha10>`**, `sha10` being the first ten characters
   of the commit built. The `-<sha10>` suffix is the lookup key a consumer uses to find the
   build of a pinned commit (the date is the build date, so it may be later than the commit).
2. **Every dated release carries `manifest.json`** with `schema: 1` in the format below, one
   entry per platform that built, each with `file`, `url`, `sha256`, `size` and `entrypoint`.
   A dated release only contains the platforms that built that night.
3. **Archives unpack into `kicad-cli/`** and the executable is at the manifest's `entrypoint`.
4. **Retention: a dated release stays for at least `KEEP_DAYS` (90) days** after it was
   published; pruning is by age only, never by count, so it does not depend on how often
   the branch changes. A consumer that pins a commit must therefore repin, or re-dispatch a
   build for its pin with the command above, within 90 days. Nothing ever deletes the
   rolling `nightly` release.
5. **`linux/runtime-packages.txt` stays at `tools/nightly/linux/runtime-packages.txt`** in
   this repository; consumers install that list rather than keeping a copy.

## Assets

```
kicad-cli-<tag>-linux-x86_64.tar.gz      (nightly: kicad-cli-linux-x86_64.tar.gz)
kicad-cli-<tag>-macos-arm64.tar.gz       (nightly: kicad-cli-macos-arm64.tar.gz)
kicad-cli-<tag>-windows-x86_64.zip       (nightly: kicad-cli-windows-x86_64.zip)
SHA256SUMS
manifest.json
```

`manifest.json` is what a consumer reads first:

```json
{
  "schema": 1,
  "repo": "TensorFleet/kicad",
  "release": "nightly",
  "tag": "nightly-20260910-0c45443da6",
  "commit": "0c45443da6168edfba53f51a1195b54d7b708b45",
  "version": "10.99.0-3760-g0c45443da6",
  "date": "20260910",
  "run_url": "https://github.com/TensorFleet/kicad/actions/runs/…",
  "assets": {
    "linux-x86_64": {
      "file": "kicad-cli-linux-x86_64.tar.gz",
      "url": "https://github.com/TensorFleet/kicad/releases/download/nightly/kicad-cli-linux-x86_64.tar.gz",
      "sha256": "…", "size": 123456789,
      "entrypoint": "kicad-cli/kicad-cli",
      "commit": "0c45443da6168edfba53f51a1195b54d7b708b45",
      "version": "10.99.0-3760-g0c45443da6",
      "tag": "nightly-20260910-0c45443da6", "date": "20260910"
    },
    "macos-arm64": { "…": "entrypoint kicad-cli/kicad-cli" },
    "windows-x86_64": { "…": "entrypoint kicad-cli/bin/kicad-cli.exe" }
  }
}
```

On the rolling release each asset carries its own `commit`: when one platform fails to
build, `nightly` keeps that platform's previous archive rather than dropping it, and the
top-level `commit` is the newest build. The dated releases only ever contain the platforms
that built that night.

The repository is public, so the `url` fields download without authentication:

```bash
curl -fsSL https://github.com/TensorFleet/kicad/releases/download/nightly/manifest.json
curl -fsSL https://github.com/TensorFleet/kicad/releases/download/nightly/kicad-cli-linux-x86_64.tar.gz | tar xz
```

A token only matters for the API rate limit when polling the manifest often. fab_pcb's
`tooling/kicad-cli/fetch.ts` is a dependency-free reference downloader (manifest →
platform → sha256 check → unpack → print the entrypoint).

## Archive layout

Every archive unpacks into a `kicad-cli/` directory:

```
kicad-cli/kicad-cli                  Linux, macOS: launcher; run this
kicad-cli/bin/kicad-cli.exe          Windows: run this
kicad-cli/KICAD_COMMIT  VERSION      provenance

Linux    bin/{kicad-cli,_pcbnew.kiface,_eeschema.kiface,_cvpcb.kiface}  lib/*.so*  share/kicad/{schemas,template}
macOS    KiCad.app/Contents/{MacOS/kicad-cli, PlugIns/*.kiface, PlugIns/3d/*.so, Frameworks/*.dylib, SharedSupport/}
Windows  bin/{kicad-cli.exe,_pcbnew.dll,_eeschema.dll,_cvpcb.dll,ki*.dll,<vcpkg + MSVC runtime>.dll}  share/kicad/
```

```
kicad-cli/kicad-cli api-server board.kicad_pcb --socket /tmp/kicad/api.sock
```

Runtime requirements:

- **Linux** (`x86_64`, built on Ubuntu 24.04): glibc ≥ 2.39 and libstdc++ from GCC 13 or
  newer, plus GTK 3, WebKitGTK 4.1, OpenGL, X11/Wayland client libraries and the
  fontconfig/freetype/harfbuzz stack — i.e. `linux/runtime-packages.txt`, which the
  workflow proves sufficient by running the smoke test on a clean `ubuntu:24.04`
  container. Everything else is in `lib/` (RUNPATH `$ORIGIN/../lib`). The launcher sets
  `KICAD_STOCK_DATA_HOME` because KiCad compiles its data path in (`/opt/kicad/share/kicad`).
  No display is needed: `kicad-cli` is a `wxAppConsole`.
- **macOS** (`arm64`, built on macOS 15 with Homebrew): self-contained
  (`Frameworks/`), ad-hoc signed, not notarised. Started from a terminal or by another
  process it runs as is; a copy that picked up the quarantine attribute (browser download)
  needs `xattr -dr com.apple.quarantine kicad-cli`. An app that ships it should sign the
  Mach-O files inside with its own identity, as electron-builder does for nested binaries.
- **Windows** (`x86_64`, MSVC + vcpkg): self-contained, including the MSVC runtime. Not
  signed.

## Layout of this directory

| File | Purpose |
|---|---|
| `matrix.sh` | the platform list (add a runner here) |
| `import-archive.sh` | verifies and repacks a macos-arm64 archive built elsewhere |
| `manifest.py` | `build` / `is-current` / `notes` for manifest.json |
| `archive.sh` | `kicad-cli/` staging tree → tar.gz / zip |
| `smoke.sh` | `version`, a DRC and an ERC through the kifaces, on files from `qa/data` |
| `release.sh` | dated + rolling releases, tag move, pruning by age (`gh`) |
| `linux/install-deps.sh`, `build.sh`, `bundle.py`, `smoke-container.sh`, `runtime-packages.txt` | Ubuntu build; `bundle.py` walks DT_NEEDED and copies every non-platform library, `patchelf`s RUNPATHs |
| `macos/install-deps.sh`, `build.sh`, `bundle.sh` | Homebrew build (same flags as fab_pcb's `build-macos.sh`); `bundle.sh` walks `otool -L`, rewrites load commands to `@rpath`, re-signs |
| `windows/setup-vcpkg.ps1`, `install-deps.ps1`, `build.ps1`, `bundle.ps1`, `import-check.ps1`, `triplets/` | vcpkg at the manifest's baseline with a files binary cache on the Actions cache; the overlay triplet builds release-only ports; `import-check.ps1` walks every static import with `dumpbin` (the `ldd` check's counterpart) |

Build requirements beyond the usual KiCad set, new with the RHI renderer (upstream, Oct
2026): `glslangValidator` and `spirv-opt` on every platform, plus `spirv-cross` on macOS,
which turns the shaders into MSL for Metal (`cmake/RHIShaderCompilation.cmake` stops the
configure without them). The Linux and macOS `install-deps.sh` install all three; on
Windows they are vcpkg host ports in `vcpkg.json`, and `build.ps1` checks for them before
the configure. macOS also needs a SQLite that is not the SDK's: the configure refuses the
SDK copy, which cannot read WAL databases. `install-deps.sh` installs Homebrew's `sqlite`
and `build.sh` passes `SQLite3_ROOT` for it. Homebrew's `nng` is 2.x now, which drops the 1.x API that
`libs/kinng` uses, so the macOS `install-deps.sh` builds a pinned nng 1.x (static) and
`build.sh` points the configure at it. Ubuntu's `libnng-dev` and the vcpkg baseline are
still 1.x.

To check a branch without publishing anything, dispatch the workflow with `publish`
unticked, e.g.
`gh workflow run nightly.yml --ref <branch> -f ref=<branch> -f force=true -f publish=false`.
The builds, bundles and smoke tests run as usual and the archives stay on the run as
artifacts for 7 days. The release job is skipped, so the `nightly` and dated releases are
not touched.

All of it runs by hand too, e.g. on Linux:

```bash
sudo tools/nightly/linux/install-deps.sh
BUILD_DIR=build/nightly tools/nightly/linux/build.sh
python3 tools/nightly/linux/bundle.py --build-dir build/nightly --out dist/kicad-cli
tools/nightly/linux/smoke-container.sh dist/kicad-cli        # needs docker (a debootstrap chroot with
                                                            # runtime-packages.txt works the same way)
tools/nightly/archive.sh dist/kicad-cli linux-x86_64 nightly-$(date +%Y%m%d)-$(git rev-parse --short=10 HEAD) out
```

## First run and cost

The first Windows run has to build every vcpkg port (OpenCASCADE, wxWidgets, Boost, ICU,
Python, …) from source. The `vcpkg install` step has a 250-minute budget of its own and
does not fail the job when it runs out: the ports it finished are saved to the Actions
cache regardless, and the next run continues from there. Until it completes, the Windows
build step fails with a message saying so, the other platforms publish normally, and the
rolling release simply has no Windows asset yet. After that, cached ports restore in
minutes and a Windows build is about an hour.

A cold Linux build takes about 95 minutes on the 4-core runner (measured), macOS one to
two hours (the Apple-silicon runners have three cores); `ccache` is saved to the Actions
cache right after the compile, so a failure in a later step does not lose it. The repository is public, so the
standard runners are free; a `linux-arm64` row on `ubuntu-24.04-arm` would work as is if
ARM Linux hosts become a target.

### macOS model loaders

Mac archives build the STEP/IGES (OCE), VRML/X3D and IDF model loaders from the same source commit as the CLI. They live in `KiCad.app/Contents/PlugIns/3d`; their dependency closure is relocated into Frameworks and each loader is signed. Packaging checks their ABI/signatures and renders both a local VRML cube and the source tree’s STEP fixture against a model-free baseline, rejecting successful-but-empty component renders. This does not bundle the external stock footprint/model libraries.

On macOS, short/full wxWidgets version names with the same Mach-O source UUID and CPU remain relative symlink aliases of one dylib. This avoids loading duplicate Objective-C classes. The render smoke test rejects duplicate-runtime warnings. Desktop consumers of older archives must preserve these relative aliases when staging and packaging.
