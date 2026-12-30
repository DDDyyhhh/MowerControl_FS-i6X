#!/usr/bin/env bash
# Remote-only production build. Never builds or programs the chassis.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
source "$root/tools/gcc15_env.sh"
source_dir="$root/OpenI6X/FS-I6X/opentx"
build_dir="${MOWER_RADIO_BUILD_DIR:-$source_dir/build-mower-user-ui-gcc15}"
python_bin=$("${MOWER_UI_PYTHON:-python3}" -c '
import sys
from PIL import Image
print(sys.executable)
') || {
  echo "遥控器构建需要 Pillow。请给所选 Python 安装 Pillow，或用 MOWER_UI_PYTHON 指定已安装的解释器。" >&2
  exit 1
}
"$python_bin" "$root/tools/test_blade_ok_ui.py"
cmake -S "$source_dir" -B "$build_dir" \
  -DCMAKE_TOOLCHAIN_FILE="$source_dir/i6x-toolchain-linux.cmake" \
  -DARM_GNU_TOOLCHAIN_ROOT="$ARM_GNU_TOOLCHAIN_ROOT" \
  -DPython3_EXECUTABLE="$python_bin" -DDISABLE_COMPANION=ON \
  -DPCB=I6X -DTRANSLATIONS=EN -DPCBI6X_MOWER_UI_SHELL=YES \
  -DPCBI6X_MOWER_UI_MOCK=NO -DPCBI6X_TICKET03_HIL_MODEL=NO \
  -DPCBI6X_MOWER_BLADE_OK=ON
cmake --build "$build_dir" --target firmware -j8
arm-none-eabi-size "$build_dir/firmware.elf"
shasum -a 256 "$build_dir/firmware.bin"
