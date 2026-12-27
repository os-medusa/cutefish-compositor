#!/usr/bin/env bash
# Opt-in native KMS smoke test on an isolated hosted Linux runner.
# Never select a physical GPU, install a different kernel, or switch VT.
# 0 = actual primary VKMS test passed; 77 = environmental skip; other = failure.
set -euo pipefail

binary=${1:?usage: tools/ci-vkms.sh /path/to/vkms_integration_test}
[[ -x "$binary" ]] || { echo "FAIL: native VKMS executable missing: $binary" >&2; exit 1; }
binary=$(readlink -f "$binary")
[[ "${GITHUB_ACTIONS:-}" == true || "${CUTEFISH_VKMS_ISOLATED:-}" == 1 ]] || {
    echo "FAIL: VKMS provisioning is only for isolated test runners" >&2
    exit 1
}

summary() {
    printf '%s\n' "$*"
    if [[ -n "${GITHUB_STEP_SUMMARY:-}" ]]; then
        printf '%s\n' "$*" >> "$GITHUB_STEP_SUMMARY"
    fi
}

skip() {
    summary "VKMS SKIP: $* (no virtual KMS pass claimed)"
    exit 77
}

[[ $(id -u) == 0 ]] || skip "VKMS device provisioning requires root in the isolated runner"
[[ -d /sys/class/drm ]] || echo "Kernel does not yet expose DRM class devices"

work=$(mktemp -d "${TMPDIR:-/tmp}/cutefish-vkms.XXXXXX")
loaded=0
cleanup() {
    local rc=$?
    trap - EXIT
    rm -f "$work/card" || true
    rmdir "$work" || true
    if (( loaded )); then
        # Only unload a module this invocation actually loaded.
        if ! timeout 15s modprobe -r vkms; then
            summary "VKMS cleanup failed: could not unload the test-owned module"
            if (( rc == 0 || rc == 77 )); then rc=1; fi
        fi
    fi
    exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

find_card() {
    local card name driver path
    for card in /sys/class/drm/card[0-9]*; do
        name=${card##*/}
        [[ $name =~ ^card[0-9]+$ && -r "$card/dev" ]] || continue
        driver=$(readlink -f "$card/device/driver" 2>/dev/null || true)
        path=$(readlink -f "$card/device" 2>/dev/null || true)
        # Newer kernels use faux devices rather than platform devices;
        # the executable also verifies drmGetVersion on the actual open fd.
        if [[ ${driver##*/} == vkms || $path =~ /vkms([./_-]|$) ]]; then
            printf '%s\n' "$card"
            return 0
        fi
    done
    return 1
}

card=$(find_card || true)
if [[ -z "$card" ]]; then
    command -v modprobe >/dev/null || skip "kmod unavailable"
    command -v modinfo >/dev/null || skip "modinfo unavailable"
    kernel=$(uname -r)
    [[ -d /lib/modules/$kernel ]] || skip "no mounted modules matching host kernel $kernel"
    if ! options=$(modinfo -p vkms 2>&1); then
        echo "$options"
        skip "VKMS module is not installed for host kernel $kernel"
    fi
    # Optional features differ by kernel. Request them only when advertised.
    args=()
    for feature in enable_cursor enable_overlay enable_default_device create_default_dev; do
        if grep -q "^${feature}:" <<< "$options"; then
            args+=("$feature=1")
        fi
    done
    was_loaded=0
    [[ ! -d /sys/module/vkms ]] || was_loaded=1
    echo "Loading VKMS for $kernel with options: ${args[*]:-(default)}"
    if ! timeout 20s modprobe vkms "${args[@]}"; then
        skip "runner could not load VKMS module"
    fi
    if (( ! was_loaded )); then loaded=1; fi
    for ((i=0; i<50; ++i)); do
        card=$(find_card || true)
        [[ -z "$card" ]] || break
        sleep 0.1
    done
fi
[[ -n "$card" ]] || skip "VKMS driver has no default KMS card; kernel/configfs capabilities differ"

# A privileged job container may have been started before VKMS was loaded.
# Bind only the selected native device into this invocation; never chmod the
# runner's /dev/dri or borrow a different card/render node.
IFS=: read -r major minor < "$card/dev"
[[ $major =~ ^[0-9]+$ && $minor =~ ^[0-9]+$ ]] || { echo "FAIL: invalid VKMS sysfs device" >&2; exit 1; }
if ! mknod -m 600 "$work/card" c "$major" "$minor"; then
    skip "cannot create a private node for the exact VKMS card"
fi
echo "Selected VKMS candidate ${card##*/} ($major:$minor), driver verified again in native executable"
test_args=()
if (( loaded )); then test_args+=(--test-owned); fi
set +e
timeout --signal=TERM --kill-after=5s 75s "$binary" "$work/card" "${test_args[@]}"
rc=$?
set -e
case "$rc" in
    0) summary "VKMS PASS: actual native atomic modeset/TEST/flip/Off completed; optional tests listed above" ;;
    77) summary "VKMS SKIP: native executable reported unavailable capability; see log" ;;
    *) summary "VKMS FAIL: native executable exited with status $rc" ;;
esac
exit "$rc"
