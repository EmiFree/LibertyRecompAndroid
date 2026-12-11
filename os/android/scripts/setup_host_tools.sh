#!/bin/bash
# Host shader tools the gta4-native override cache needs at build time.
#   - DXC: the copy bundled in tools/XenosRecomp (1.8.2407) crashes on the
#     Bink pixel shaders, so a newer official release is used.
#   - glslangValidator: GLSL overrides (motion blur).
#   - spirv-val ships with the NDK and needs no download.
# Everything lands in out/host-tools inside the repository.
#
# Windows (Git Bash): dxc/bin/x64/dxc.exe and glslang/bin/glslangValidator.exe.
# Linux: dxc/lib/libdxcompiler.so (loaded by the bundled dxc-linux through
# LD_LIBRARY_PATH, as on macOS) and glslang/bin/glslangValidator.
set -euo pipefail
. "$(dirname "$0")/env.sh"
DEST="$REPO/out/host-tools"
DXC_TAG="v1.9.2609"
DXC_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/$DXC_TAG/dxc_2026_09_29.zip"
GLSLANG_VERSION="16.6.0"
GLSLANG_URL="https://github.com/KhronosGroup/glslang/releases/download/$GLSLANG_VERSION/glslang-$GLSLANG_VERSION-windows-x86_64-release.zip"
mkdir -p "$DEST"
cd "$DEST"

if [ "$NDK_HOST" = windows-x86_64 ]; then
  if [ ! -x dxc/bin/x64/dxc.exe ]; then
    curl -fsSL -o dxc.zip "$DXC_URL"
    # The archive uses backslash separators, which unzip mangles.
    powershell -NoProfile -Command "Expand-Archive -Force dxc.zip dxc"
  fi
  if [ ! -x glslang/bin/glslangValidator.exe ]; then
    curl -fsSL -o glslang.zip "$GLSLANG_URL"
    unzip -q -o glslang.zip -d glslang
    cp glslang/bin/glslang.exe glslang/bin/glslangValidator.exe
  fi
  dxc/bin/x64/dxc.exe --version
  glslang/bin/glslangValidator.exe --version | head -1
  exit 0
fi

# Linux. The DXC release names its Linux archive by build date, so it is
# looked up in the release (DXC_LINUX_URL overrides the lookup).
if [ ! -f dxc/lib/libdxcompiler.so ]; then
  url="${DXC_LINUX_URL:-}"
  if [ -z "$url" ]; then
    auth=()
    [ -n "${GITHUB_TOKEN:-}" ] && auth=(-H "Authorization: Bearer $GITHUB_TOKEN")
    url=$(curl -fsSL "${auth[@]}" \
            "https://api.github.com/repos/microsoft/DirectXShaderCompiler/releases/tags/$DXC_TAG" |
          python -c 'import json, sys
for asset in json.load(sys.stdin)["assets"]:
    if asset["name"].startswith("linux_dxc") and asset["name"].endswith(".tar.gz"):
        print(asset["browser_download_url"]); break')
  fi
  [ -n "$url" ] || { echo "!! no Linux DXC archive in $DXC_TAG; set DXC_LINUX_URL"; exit 1; }
  rm -rf dxc dxc-linux && mkdir -p dxc-linux dxc/bin dxc/lib
  curl -fsSL -o dxc-linux.tar.gz "$url"
  tar -xzf dxc-linux.tar.gz -C dxc-linux
  cp "$(find dxc-linux -name libdxcompiler.so -type f | head -1)" dxc/lib/
  cp "$(find dxc-linux -path '*/bin/dxc*' -type f | head -1)" dxc/bin/dxc
  chmod +x dxc/bin/dxc
  rm -rf dxc-linux dxc-linux.tar.gz
fi
if [ ! -x glslang/bin/glslangValidator ]; then
  curl -fsSL -o glslang.zip \
    "https://github.com/KhronosGroup/glslang/releases/download/$GLSLANG_VERSION/glslang-$GLSLANG_VERSION-linux-x86_64-release.zip"
  rm -rf glslang && unzip -q -o glslang.zip -d glslang && rm -f glslang.zip
  [ -e glslang/bin/glslangValidator ] || cp glslang/bin/glslang glslang/bin/glslangValidator
  chmod +x glslang/bin/glslangValidator
fi
LD_LIBRARY_PATH="$DEST/dxc/lib" dxc/bin/dxc --version
glslang/bin/glslangValidator --version | head -1
