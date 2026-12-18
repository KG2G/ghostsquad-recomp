#!/bin/sh
# Builds dist/GhostSquad-recomp-x86_64.AppImage inside the Ubuntu 22.04 container
# (tools/appimage/Dockerfile). Needs docker and the generated code (generated/).
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
# Known shaders from the local cache (work/shadercache), built at startup by fresh installs.
python3 "$root/tools/make_shader_seed.py" || echo "warning: no shader seed (fresh installs compile shaders while playing)"
docker build -t gs-appimage "$root/tools/appimage"
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$root:/src" -w /src gs-appimage sh -c '
  set -e
  cmake -S . -B build-appimage -G Ninja -DCMAKE_BUILD_TYPE=Release -DGSQUAD_NATIVE=OFF -DGSQUAD_STATIC_SHADERC=ON \
        -DVulkan_INCLUDE_DIR=/src/work/third_party/Vulkan-Headers/include
  cmake --build build-appimage --target ghostsquad
  rm -rf build-appimage/AppDir
  linuxdeploy --appdir build-appimage/AppDir -e build-appimage/runtime/ghostsquad \
      -d tools/appimage/ghostsquad-recomp.desktop -i tools/appimage/ghostsquad-recomp.png --output appimage
  mkdir -p dist && mv -f Ghost_Squad*-x86_64.AppImage dist/GhostSquad-recomp-x86_64.AppImage
'
echo "built $root/dist/GhostSquad-recomp-x86_64.AppImage"
