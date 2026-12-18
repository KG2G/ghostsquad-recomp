#!/bin/sh
# Builds dist/GhostSquad-recomp-windows-x64.exe with MinGW-w64 inside a container
# (tools/windows/Dockerfile). Needs docker and the generated code (generated/).
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
# Known shaders from the local cache (work/shadercache), built at startup by fresh installs.
python3 "$root/tools/make_shader_seed.py" || echo "warning: no shader seed (fresh installs compile shaders while playing)"
docker build -t gs-windows "$root/tools/windows"
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$root:/src" -w /src gs-windows sh -c '
  set -e
  cmake -S . -B build-windows -G Ninja -DCMAKE_TOOLCHAIN_FILE=/opt/toolchain.cmake -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_PREFIX_PATH=/opt/win64 -DGSQUAD_NATIVE=OFF -DGSQUAD_STATIC_SHADERC=ON
  cmake --build build-windows --target ghostsquad
  x86_64-w64-mingw32-strip -o build-windows/ghostsquad-stripped.exe build-windows/runtime/ghostsquad.exe
  mkdir -p dist && cp build-windows/ghostsquad-stripped.exe dist/GhostSquad-recomp-windows-x64.exe
'
echo "built $root/dist/GhostSquad-recomp-windows-x64.exe"
