#!/usr/bin/env bash
# Builds one firmware target and writes its merged image (+ individual parts) to dist/.
#
# Usage (from the repository root, inside an ESP-IDF environment):
#   bash .github/scripts/build_target.sh <c6-standalone|c6-companion|c3-companion>
#
# Outputs:
#   dist/<merged image>.bin                  flash at offset 0x0
#   dist/parts/<target>/{app,bootloader,partition-table}.bin
set -euo pipefail

target_id="${1:?usage: build_target.sh <c6-standalone|c6-companion|c3-companion>}"
root="$(pwd)"
mkdir -p "${root}/dist/parts/${target_id}"

case "${target_id}" in
  c6-standalone)
    chip=esp32c6
    project_dir="${root}"
    build_dir="${root}/build"
    merged=ha_valve_regulator-esp32c6-merged.bin
    app_bin=ha_valve_regulator.bin
    idf_extra=()
    ;;
  c6-companion)
    chip=esp32c6
    project_dir="${root}"
    build_dir="${root}/build_c6_companion"
    merged=ha_valve_regulator-esp32c6-companion-merged.bin
    app_bin=ha_valve_regulator.bin
    # Remove any stale sdkconfig from prior local runs so defaults overlays always apply.
    rm -f "${root}/sdkconfig.c6_companion"
    # Separate sdkconfig + defaults overlay so it never clashes with the standalone build.
    idf_extra=(-DSDKCONFIG="${root}/sdkconfig.c6_companion"
               "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.companion")
    ;;
  c3-companion)
    chip=esp32c3
    project_dir="${root}/companion_c3"
    build_dir="${root}/companion_c3/build"
    merged=ha_valve_regulator-esp32c3-web-companion-merged.bin
    app_bin=valve_companion_c3.bin
    idf_extra=()
    ;;
  *)
    echo "Unknown target: ${target_id}" >&2
    exit 2
    ;;
esac

export IDF_TARGET="${chip}"
cd "${project_dir}"
idf.py -B "${build_dir}" ${idf_extra[@]+"${idf_extra[@]}"} set-target "${chip}"
idf.py -B "${build_dir}" ${idf_extra[@]+"${idf_extra[@]}"} build

case "${target_id}" in
  c6-standalone)
    if grep -q '^CONFIG_VALVE_MODE_COMPANION=y$' "${root}/sdkconfig"; then
      echo "Error: c6-standalone build unexpectedly has CONFIG_VALVE_MODE_COMPANION=y" >&2
      exit 1
    fi
    ;;
  c6-companion)
    if ! grep -q '^CONFIG_VALVE_MODE_COMPANION=y$' "${root}/sdkconfig.c6_companion"; then
      echo "Error: c6-companion build is missing CONFIG_VALVE_MODE_COMPANION=y" >&2
      exit 1
    fi
    ;;
esac

cd "${build_dir}"
esptool.py --chip "${chip}" merge_bin -o "${root}/dist/${merged}" @flash_args
cp "${app_bin}" "${root}/dist/parts/${target_id}/app.bin"
cp bootloader/bootloader.bin "${root}/dist/parts/${target_id}/bootloader.bin"
cp partition_table/partition-table.bin "${root}/dist/parts/${target_id}/partition-table.bin"
echo "Built ${target_id}: dist/${merged}"
