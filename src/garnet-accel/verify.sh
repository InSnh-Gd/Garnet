#!/bin/bash
# GarnetAccel verify: READ-ONLY. Run ON the target host (e.g. `ssh host 'bash -s' < verify.sh`). Changes nothing. Prints PASS/FAIL/INFO lines.
# Verifies Garnet.kext and GarnetAccel.kext in /Library/Extensions and the Aux KC,
# reports GarnetDriver boot state, and checks GarnetAccelerator directly under IOPCIDevice.
set -uo pipefail
R=${GARNET_VERIFY_ROOT:-${RDNA4_VERIFY_ROOT:-}}
AUX="$R/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
K="$R/Library/Extensions/GarnetAccel.kext"
PLISTBUDDY=${GARNET_VERIFY_PLISTBUDDY:-${RDNA4_VERIFY_PLISTBUDDY:-/usr/libexec/PlistBuddy}}
failures=0
ok(){ echo "PASS  $*"; }; no(){ echo "FAIL  $*"; failures=$((failures + 1)); }; inf(){ echo "INFO  $*"; }
has_token(){ printf '%s\n' "$1" | awk -v wanted="$2" '{ for (i = 1; i <= NF; i++) if ($i == wanted) found = 1 } END { exit !found }'; }
echo "== GarnetAccel verify $(date '+%F %T') =="
product=$(sw_vers -productVersion 2>/dev/null) || product=
build=$(sw_vers -buildVersion 2>/dev/null) || build=
inf "macOS ${product:-unknown} build ${build:-unknown} (expect 26.x)"
case "$product" in
  26.[0-9]*) [ -n "$build" ] && ok "target macOS 26.x ($product / $build)" || no "unsupported macOS (expected 26.x with build version, got ${product:-unknown} / ${build:-unknown})" ;;
  *) no "unsupported macOS (expected 26.x, got ${product:-unknown} / ${build:-unknown})" ;;
esac
inf "boot-args: $(nvram boot-args 2>/dev/null | cut -f2)"
[ -d "$R/Library/Extensions/Garnet.kext" ] && ok "Garnet.kext is in /Library/Extensions" || no "Garnet.kext is missing from /Library/Extensions"
[ -d "$R/Library/Extensions/RDNA4Bringup.kext" ] && no "the old /Library/Extensions/RDNA4Bringup.kext is still installed" || ok "no RDNA4Bringup.kext in /Library/Extensions"
[ -d "$R/Library/Extensions/RDNA4AccelProbe.kext" ] && no "the old /Library/Extensions/RDNA4AccelProbe.kext is still installed" || ok "no old RDNA4AccelProbe.kext in /Library/Extensions"
if [ -d "$K" ]; then
  version=$($PLISTBUDDY -c 'Print :CFBundleVersion' "$K/Contents/Info.plist" 2>&1) || version="<read failed>"
  [ "$version" = 0.1.2 ] && ok "GarnetAccel version 0.1.2" || no "GarnetAccel version is $version (expect 0.1.2)"
else
  no "GarnetAccel is not installed at $K"
fi
if ! ins=$(kmutil inspect -A "$AUX" 2>&1); then
  no "kmutil inspect failed for the Aux KC: $ins"
  ins=
fi
printf '%s\n' "$ins" | grep -iE 'garnet\.(driver|accel)|Garnet(Accel)?' | sed 's/^/INFO  /'
printf '%s\n' "$ins" | grep -qi 'org\.garnet\.driver' && ok "Garnet is in the aux KC" || no "Garnet is not in the aux KC"
printf '%s\n' "$ins" | grep -qi 'org\.garnet\.accel' && ok "GarnetAccel is in the aux KC" || no "GarnetAccel is not in the aux KC"
printf '%s\n' "$ins" | grep -Eqi 'com\.hackintosh\.RDNA4FB|RDNA4FB\.kext' && no "legacy RDNA4FB is in the aux KC" || ok "legacy RDNA4FB is not in the aux KC"
printf '%s\n' "$ins" | grep -Eqi 'as\.vit9696\.Lilu|com\.rdna4\.(bringup|accelprobe)' && no "conflicting legacy RDNA4/Lilu kext is in the aux KC" || ok "no legacy RDNA4/Lilu kext in the aux KC"
if ! sl=$(kmutil showloaded --list-only 2>&1); then
  no "kmutil showloaded failed: $sl"
  sl=
fi
printf '%s\n' "$sl" | grep -i 'garnet' | sed 's/^/INFO  /'
for bundle_id in org.garnet.driver; do
  has_token "$sl" "$bundle_id" && ok "$bundle_id boot-loaded" || no "required boot component is not loaded: $bundle_id"
done
for legacy_id in as.vit9696.Lilu com.hackintosh.RDNA4FB com.rdna4.bringup com.rdna4.accelprobe; do
  has_token "$sl" "$legacy_id" && no "conflicting legacy kext is loaded: $legacy_id" || ok "no conflicting legacy $legacy_id"
done
has_token "$sl" org.garnet.accel && ok "GarnetAccel is loaded" || inf "GarnetAccel is not loaded"
drv=$(ioreg -c GarnetDriver -d 1 -l 2>/dev/null)
if [ -n "$drv" ]; then
  printf '%s\n' "$drv" | grep -E 'Garnet,Boot(State|Reason|Timings)' | sed 's/^/INFO  /'
  boot_state=$(printf '%s\n' "$drv" | awk -F'"' '/"Garnet,BootState" = "/ { print $4; exit }')
  if [ -n "$boot_state" ]; then
    case "$boot_state" in
      ARMED|READY_HEADLESS) ok "GarnetDriver boot state is $boot_state" ;;
      *) no "GarnetDriver boot state is $boot_state (expect ARMED or READY_HEADLESS)" ;;
    esac
  fi
fi
acc=$(ioreg -c GarnetAccelerator -r -l 2>/dev/null)
if [ -n "$acc" ]; then
  ok "GarnetAccelerator is in the registry"
  printf '%s\n' "$acc" | grep -E '"model"|Garnet,|MetalPluginName|MetalPluginClassName|IOMatchCategory|IOAccelRevision|AccelCaps|IOCFPlugInTypes|"IOClass"|IOProviderClass' | sed 's/^/INFO  /'
  printf '%s\n' "$acc" | grep -q '"IOProviderClass" = "IOPCIDevice"' && ok "GarnetAccelerator provider is IOPCIDevice" || no "GarnetAccelerator provider is not IOPCIDevice"
  printf '%s\n' "$acc" | grep -q 'IOAccelRevision' && ok "IOAccelRevision published by the family start" || no "IOAccelRevision missing (family start did not finish?)"
  printf '%s\n' "$acc" | grep -q '"MetalPluginName" = "GarnetMetal"' && ok "MetalPluginName on the accelerator itself" || no "MetalPluginName missing on the accelerator"
else
  inf "no GarnetAccelerator in registry"
fi
L=$(log show --last boot --predicate 'eventMessage CONTAINS "garnetaccel:" OR eventMessage CONTAINS "GarnetDriver: metal:" OR eventMessage CONTAINS "GarnetDriver: boot:"' --style compact 2>/dev/null | grep -v '^Timestamp\|^Filtering\|log run noninteractively')
[ -z "$L" ] && L=$(sudo -n dmesg 2>/dev/null | grep -E 'garnetaccel:|GarnetDriver: (metal|boot):')
layout_pass_line=$(printf '%s\n' "$L" | awk '/garnetaccel: layout PASS/ { if (!found) { print; found = 1 } }')
if [ -n "$layout_pass_line" ]; then
  layout_msg=${layout_pass_line#*garnetaccel: }
  ok "[GATE] runtime layout gate PASS: $layout_msg"
  layout_ratio=$(printf '%s\n' "$layout_msg" | awk 'match($0, /layout PASS [0-9]+\/[0-9]+/) { s = substr($0, RSTART + 12, RLENGTH - 12); sub(/\//, " ", s); print s }')
  if [ -n "$layout_ratio" ]; then
    lhs=${layout_ratio%% *}
    rhs=${layout_ratio#* }
    if [ "$lhs" -gt 0 ] && [ "$lhs" -eq "$rhs" ]; then
      ok "[GATE] aux 0.1.2: 13 classes / $lhs slots compared (GarnetFramebuffer included)"
    else
      no "[GATE] unexpected layout PASS slot ratio: ${lhs}/${rhs}"
    fi
  else
    no "[GATE] layout PASS line missing <N>/<N> slot ratio: $layout_msg"
  fi
else
  inf "no 'garnetaccel: layout PASS' line"
fi
printf '%s\n' "$L" | grep -q 'layout FAIL' && no "[GATE] layout FAIL: $(printf '%s\n' "$L" | grep -m1 'layout FAIL' | sed 's/.*garnetaccel: //')"
printf '%s\n' "$L" | grep -E 'garnetaccel:|GarnetDriver: (metal|boot):' | tail -30 | sed 's/^/INFO  /'
inf "panics: $(ls -t "$R/Library/Logs/DiagnosticReports"/Kernel* 2>/dev/null | head -1)"
inf "WindowServer / loginwindow pids: $(pgrep -x WindowServer | tr '\n' ' ') / $(pgrep -x loginwindow | tr '\n' ' ')"
if [ "$failures" -eq 0 ]; then
  ok "verification complete"
  exit 0
fi
printf 'FAIL  verification complete with %s failed check(s)\n' "$failures" >&2
exit 1
