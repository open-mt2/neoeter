#!/usr/bin/env bash
# Runs a test with the Khronos validation layer enabled and fails on any
# validation message. The layer is optional: when it is not found the check is
# skipped (exit 77, ctest SKIP_RETURN_CODE) so the suite still runs on minimal
# machines without reporting a silent pass.
#
# Synchronization validation is requested through the legacy layer setting
# VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true, which both the 1.3.x and the 1.4.x
# validation layers accept without a VALIDATION-SETTINGS warning. The
# deprecated VK_LAYER_ENABLES feature-enable list is not set: with layer
# 1.4.370.0 it produced a VALIDATION-SETTINGS warning on every clean run.
# Message delivery uses the VK_EXT_debug_utils messenger the Vulkan backend
# installs.
#
# The layer manifest is looked up in VK_LAYER_PATH (colon-separated, so an
# unpacked layer can be exercised without installing it) and then in the
# system explicit_layer.d directory.
set -uo pipefail

binary="${1:?usage: run_validation.sh <test_binary> [args...]}"
shift

layer_found=0
if [ -n "${VK_LAYER_PATH:-}" ]; then
    IFS=':' read -r -a layer_dirs <<< "$VK_LAYER_PATH"
    for dir in "${layer_dirs[@]}"; do
        if [ -n "$dir" ] && ls "$dir"/*validation*.json >/dev/null 2>&1; then
            layer_found=1
            break
        fi
    done
fi
if [ "$layer_found" -ne 1 ] && ls /usr/share/vulkan/explicit_layer.d/*validation*.json >/dev/null 2>&1; then
    layer_found=1
fi
if [ "$layer_found" -ne 1 ]; then
    echo "SKIP: VK_LAYER_KHRONOS_validation is not installed"
    exit 77
fi

log="$(mktemp)"
trap 'rm -f "$log"' EXIT

VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true \
VK_LOADER_DEBUG=layer \
    "$binary" "$@" >"$log" 2>&1
status=$?
if [ "$status" -eq 77 ]; then
    echo "SKIP: the test could not create a surface"
    exit 77
fi
if [ "$status" -ne 0 ]; then
    echo "golden test failed (exit $status)"
    tail -20 "$log"
    exit 1
fi

if grep -qiE "VUID-|SYNC-|VALIDATION-SETTINGS|Validation Error|Validation Warning" "$log"; then
    echo "validation messages found:"
    grep -iE "VUID-|SYNC-|VALIDATION-SETTINGS|Validation Error|Validation Warning" "$log" | head -20
    exit 1
fi

if ! grep -q 'Insert instance layer "VK_LAYER_KHRONOS_validation"' "$log"; then
    # The messenger alone does not prove the layer loaded: require the loader's
    # activation line for the Khronos validation layer.
    echo "SKIP: VK_LAYER_KHRONOS_validation was not activated by the loader"
    exit 77
fi
if ! grep -q "debug utils messenger installed" "$log"; then
    # Without the messenger the layer has nowhere to report; do not claim clean.
    echo "SKIP: the test did not install a validation messenger"
    exit 77
fi
echo "validation clean (VK_LAYER_KHRONOS_validation activated)"
