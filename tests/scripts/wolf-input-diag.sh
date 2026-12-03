#!/usr/bin/env bash
set -euo pipefail

repo=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
source "$repo/scripts/wolf-input-diag.sh"

fixture=$(mktemp -d)
trap 'rm -rf -- "$fixture"' EXIT
RULES_FILE="$repo/85-wolf.rules"

# The new identity is covered by its physical path, while legacy names still match.
rule_matches_attribute phys wolf/xbox
rule_matches_attribute name 'Wolf X-Box One (virtual) pad'
rule_matches_attribute name 'Wolf DualSense (virtual) pad'
if rule_matches_attribute name 'Microsoft X-Box One pad'; then
  die "The standard Xbox name must not isolate physical Xbox controllers."
fi
if rule_matches_attribute phys usb-test/input0; then
  die "A physical controller path must not match Wolf's rule."
fi

make_input() {
  local event="$1" name="$2" phys="$3"
  local path="$fixture/class/input/$event"
  mkdir -p "$path/device"
  printf '13:1\n' > "$path/dev"
  printf '%s\n' "$name" > "$path/device/name"
  printf '%s\n' "$phys" > "$path/device/phys"
}

make_input event900001 'Microsoft X-Box One pad' wolf/xbox
make_input event900002 'Microsoft X-Box One pad' usb-test/input0
make_input event900003 'Wolf Nintendo (virtual) pad' ''
make_input event900004 'Unrelated virtual pad' other/xbox

# Keep the fixture independent of the host's udev database.
udevadm() { return 0; }
devices=$(host_wolf_devices "$fixture")
[[ "$devices" == *'/dev/input/event900001'* ]]
[[ "$devices" == *'/dev/input/event900003'* ]]
[[ "$devices" != *'/dev/input/event900002'* ]]
[[ "$devices" != *'/dev/input/event900004'* ]]

# Old host rules must report the renamed pad as uncovered until upgraded.
grep -v 'ATTRS{phys}' "$repo/85-wolf.rules" > "$fixture/old.rules"
RULES_FILE="$fixture/old.rules"
if rule_matches_attribute phys wolf/xbox; then
  die "Old rules unexpectedly match the Xbox physical path."
fi
rule_matches_attribute name 'Wolf X-Box One (virtual) pad'

printf 'Xbox marker, legacy discovery, physical-pad exclusion, and rule upgrade checks passed.\n'
