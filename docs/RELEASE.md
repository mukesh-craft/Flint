# Release process (v1 track)

## Versioning (semver freeze)

- Versions live in `VERSION` (single line, `A.B.C`) and follow
  [semver](https://semver.org/spec/v2.0.0/): MAJOR = breaking IR/CLI/
  language change, MINOR = new feature, PATCH = fix.
- `CHANGELOG.md` (Keep a Changelog) is the source of truth for what
  changed; every PR adds an `Unreleased` entry. No changelog entry =
  no merge.
- `driver/VERSIONS` pins the LLVM toolchain + `RUNTIME_ABI` contract.
  Bumping either requires a MINOR version and a migration note.

## Signed tags

- Tags are `vA.B.C` and MUST be signed (`git tag -s vA.B.C -m "..."`).
  The tag message carries the `CHANGELOG.md` section for that version.
- Verify with `git tag -v vA.B.C`. CI publishes the SBOM
  (`python3 tools/sbom.py > sbom.json`) as a release artifact; the
  SBOM `documentVersion` must equal the tag.

## Release checklist

1. `bash tests/v1_gate_check.sh ./flintc --full` green (includes fmt,
   errors-catalog, decl-order, differential, driver, ladder 21,
   parse-gate/fixpoint/lexdiff corpora, tutorial).
2. Nightly green: perf-ratio gate within +10% (`bench/compile_time/`),
   100-seed fuzz with zero self-bugs (`fuzz/run.sh 1 100`).
3. `CHANGELOG.md`: move `Unreleased` to `[A.B.C] — YYYY-MM-DD`.
4. If codegen changed since the last release, bump the cache salt
   (`flintc-vNNN` in `src/main.cpp` fingerprint) so stale cached
   modules/binaries can never be reused.
5. Bump `VERSION`, regenerate `sbom.json`, attach both to the tag.
6. `git tag -s vA.B.C`, `git push --tags`.

## macOS release build (arm64, this machine's recipe)

Built 2026-12-16 for v0.0.23 (LLVM 20.1.8; `driver/VERSIONS` pins
21.1.8 validated on Termux — see the release notes caveat):

```bash
brew install llvm@20 python@3.11   # versioned kegs; no bare `python3` symlink
mkdir -p /tmp/flintshim2
ln -sf /opt/homebrew/bin/python3.11 /tmp/flintshim2/python3
ln -sf /opt/homebrew/bin/python3.11-config /tmp/flintshim2/python3-config
export PATH="/tmp/flintshim2:/opt/homebrew/opt/llvm@20/bin:$PATH"
rm -f *.o flintc flint flintc_prof   # no stale objects in a release build
CXX="clang++ -Wno-unused-command-line-argument" bash build.sh
# (wrapper: Homebrew clang errors on the unused -pie flag under -Werror;
#  shim: macOS system python3 has no python3-config)
```

Stage a prefix tree (the layout `install.sh` manages and the one
`flintc` searches relative to its real executable path — see
`gResourceDirs`/`rtObj` in `src/main.cpp`): executables in `bin/`,
runtime objects and stdlib modules in `lib/flint/`, bundled dylibs in
`lib/`. Extracted anywhere, the folder works from any working
directory once `bin/` is on PATH or linked into `~/.local/bin` by
the shipped `install.sh`:

```bash
STAGE=/tmp/flint-release/flint-0.0.23-macos-arm64
mkdir -p "$STAGE/bin" "$STAGE/lib/flint/std"
cp flintc flint flint-fmt "$STAGE/bin/"
cp *.o "$STAGE/lib/flint/"
cp std/*.fl "$STAGE/lib/flint/std/"
cp LICENSE install.sh "$STAGE/"
cp /opt/homebrew/opt/llvm@20/lib/libLLVM.dylib "$STAGE/lib/"
cp /opt/homebrew/opt/zstd/lib/libzstd.1.dylib "$STAGE/lib/"
strip -x "$STAGE/lib/libLLVM.dylib" "$STAGE/lib/libzstd.1.dylib"
install_name_tool -id @rpath/libLLVM.dylib "$STAGE/lib/libLLVM.dylib"
install_name_tool -change /opt/homebrew/opt/zstd/lib/libzstd.1.dylib @rpath/libzstd.1.dylib "$STAGE/lib/libLLVM.dylib"
install_name_tool -id @rpath/libzstd.1.dylib "$STAGE/lib/libzstd.1.dylib"
install_name_tool -change /opt/homebrew/opt/llvm@20/lib/libLLVM.dylib @rpath/libLLVM.dylib "$STAGE/bin/flintc"
install_name_tool -add_rpath @loader_path/../lib "$STAGE/bin/flintc"   # if no LC_RPATH yet
install_name_tool -add_rpath @loader_path/../lib "$STAGE/bin/flint" 2>/dev/null || true
codesign --force --sign - "$STAGE/lib/libLLVM.dylib" "$STAGE/lib/libzstd.1.dylib" "$STAGE/bin/flintc" "$STAGE/bin/flint"
```

Verify in a bare environment (no Homebrew on PATH), then tar + checksum:

```bash
env -i HOME=/tmp/reltest/home PATH=/usr/bin:/bin TMPDIR=/tmp/reltest/tmp \
  "$STAGE/bin/flint" run hello.fl    # plus an arrays program and a std.json import
# and from an unrelated cwd with only the staged bin/ on PATH:
(cd /tmp && env -i HOME=/tmp/reltest/home PATH="$STAGE/bin:/usr/bin:/bin" TMPDIR=/tmp/reltest/tmp \
  flint run hello.fl)            # must print hello.fl's output, not a runtime.o error
tar -czf flint-0.0.23-macos-arm64.tar.gz -C /tmp/flint-release flint-0.0.23-macos-arm64
shasum -a 256 flint-0.0.23-macos-arm64.tar.gz > SHA256SUMS
python3 tools/sbom.py > sbom.json
gh release create v0.0.23 --title "Flint 0.0.23" --notes-file NOTES.md \
  flint-0.0.23-macos-arm64.tar.gz SHA256SUMS sbom.json
```

Unsigned fallback: without a GPG key on the build machine the tag is
created unsigned by `gh release create` and binaries are ad-hoc signed;
say so in the release notes (as v0.0.23 does).
