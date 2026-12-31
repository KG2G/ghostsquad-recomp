#!/bin/sh
# Builds dist/GhostSquad-recomp-windows-x64.exe (and the .zip with recomplauncher.json) with MinGW-w64 inside a container
# (tools/windows/Dockerfile). Needs docker and the generated code (generated/).
set -e
# The Wii extras (Wii file import; Training, Ninja, Paradise) are in every build; GSQUAD_WII=0 leaves them out
# (dist/GhostSquad-recomp-nowii-*, for testing).
if [ "$GSQUAD_WII" = 0 ]; then wii=OFF; tag=-nowii; else wii=ON; tag=; fi
root=$(cd "$(dirname "$0")/../.." && pwd)
# Known shaders from the local cache (work/shadercache), built at startup by fresh installs.
python3 "$root/tools/make_shader_seed.py" || echo "warning: no shader seed (fresh installs compile shaders while playing)"
docker build -t gs-windows "$root/tools/windows"
docker run --rm -e wii=$wii -e tag=$tag -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$root:/src" -w /src gs-windows sh -c '
  set -e
  cmake -S . -B build-windows -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/toolchain.cmake -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH=/opt/win64 -DGSQUAD_NATIVE=OFF -DGSQUAD_STATIC_SHADERC=ON -DGSQUAD_WII=$wii
  cmake --build build-windows --target ghostsquad
  x86_64-w64-mingw32-strip -o build-windows/ghostsquad-stripped.exe build-windows/runtime/ghostsquad.exe
  mkdir -p dist && cp build-windows/ghostsquad-stripped.exe dist/GhostSquad-recomp${tag}-windows-x64.exe
'
# The release zip for RecompLauncher: the same program with recomplauncher.json beside it (a plain .exe can't carry
# the file; the .exe stays in the release for the program's own updater and for players who want just it).
python3 - "$root/dist/GhostSquad-recomp${tag}-windows-x64" "$root/recomplauncher.json" <<'EOF'
import sys, zipfile
base, manifest = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(base + ".zip", "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.write(base + ".exe", base.rsplit("/", 1)[-1] + ".exe")
    z.write(manifest, "recomplauncher.json")
EOF
echo "built $root/dist/GhostSquad-recomp${tag}-windows-x64.exe and .zip"
