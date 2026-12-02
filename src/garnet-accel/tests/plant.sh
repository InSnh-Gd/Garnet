#!/usr/bin/env zsh
# plant.sh - planted breaks for tests/host_test.cpp (GarnetAccel aux kext, 0.0.8). For each plant: copy the real sources into a scratch tree, apply the break (exact-once
# replacements; the script first proves each replaced text occurs exactly once), compile the real test against the scratch tree and demand that it FAILS. A plant the suite
# lets through is a hole: the script exits non-zero and says which. The CONTROL (no break) must pass.
#   tools/native/garnetaccel/tests/plant.sh [first last]     (BRING_ROOT=<bring-up tree root> to compare the two GarnetMetalOps.h copies; default: the tree this script lives in)
set -u
HERE="$(cd "$(dirname "$0")/.." && pwd)"
if [ -n "${BRING_ROOT:-}" ]; then
  case "$BRING_ROOT" in
    /*) BRING="$BRING_ROOT" ;;
    *)  BRING="$(cd "$HERE/$BRING_ROOT" && pwd)" ;;
  esac
else
  BRING="$(cd "$HERE/../.." && pwd)"
fi
SCR="${TMPDIR:-/tmp}/garnetaccel-plant.$$"
trap 'rm -rf "$SCR"' EXIT
escaped=0; total=0
FIRST=${1:-0}; LAST=${2:-9999}

fresh() {
  rm -rf "$SCR"; mkdir -p "$SCR/tests"
  cp -R "$HERE/src" "$SCR/src"; cp -R "$HERE/gates" "$SCR/gates"; mkdir -p "$SCR/build/gen"; cp "${BUILD:-$HERE/build}/gen/garnet_tramp.inc" "$SCR/build/gen/" 2>/dev/null
  cp "$HERE/Info.plist" "$HERE/Makefile" "$SCR/"
  cp "$HERE/tests/host_test.cpp" "$SCR/tests/"
  cp "$HERE/INSTALL.md" "$SCR/"; mkdir -p "$SCR/ioaccel"; cp "${GARNET_LAYOUT_OUT:-$HERE/../../tools/ioaccel-layout/layout-out}/vtables/IOFramebuffer.tsv" "$SCR/ioaccel/"     # copy INSTALL.md pins and KC vtable listing for framebuffer tests
}
build_run() {
  local out
  if [ -n "${PLANT_DRY:-}" ]; then echo "(dry run: applicability only)"; return 1; fi
  out=$(cd "$SCR" && clang++ -std=c++17 -Wall -Wextra -O0 -I src tests/host_test.cpp -o "$SCR/t" 2>&1)
  if [ $? -ne 0 ]; then echo "CAUGHT at compile time: $(echo "$out" | grep -m1 -E 'error' | cut -c1-140)"; return 2; fi
  out=$(cd "$SCR" && perl -e 'alarm 120; exec @ARGV' ./t . "$BRING" 2>&1)
  local trc=$?
  if [ $trc -eq 0 ]; then echo "the suite passed: $(echo "$out" | tail -1)"; return 0; fi
  if [ $trc -ge 128 ]; then echo "CAUGHT by a crash or hang (signal $((trc-128)))"; return 1; fi
  echo "CAUGHT by $(echo "$out" | grep -c '^FAIL') check(s); first: $(echo "$out" | grep -m1 '^FAIL' | cut -c1-130)"; return 1
}
plant() {   # plant <id> <file relative to the aux dir> <description> <old1> <new1> [<old2> <new2> ...]
  local id="$1" file="$2" desc="$3"; shift 3
  if [ "$id" -lt "$FIRST" ] || [ "$id" -gt "$LAST" ]; then return; fi
  fresh
  local pairs=""
  while [ $# -ge 2 ]; do pairs="${pairs}${1}"$'\x1e'"${2}"$'\x1d'; shift 2; done
  PAIRS="$pairs" FILE="$SCR/$file" python3 - <<'PY'
import os,sys
p=os.environ['FILE']; s=open(p).read()
for pair in os.environ['PAIRS'].split('\x1d'):
    if not pair: continue
    o,n=pair.split('\x1e')
    if s.count(o)!=1:
        print("PLANT TEXT NOT FOUND EXACTLY ONCE (%d): %r" % (s.count(o), o[:80])); sys.exit(3)
    s=s.replace(o,n)
open(p,'w').write(s)
PY
  local rc=$?
  total=$((total+1))
  if [ $rc -ne 0 ]; then echo "PLANT $id: $desc: THE PLANT ITSELF DID NOT APPLY"; escaped=$((escaped+1)); return; fi
  local msg; msg=$(build_run); local brc=$?
  if [ $brc -eq 0 ]; then echo "PLANT $id: $desc: *** ESCAPED ($msg) ***"; escaped=$((escaped+1)); else echo "PLANT $id: $desc: $msg"; fi
}
control() {
  fresh; total=$((total+1))
  local msg; msg=$(build_run); local brc=$?
  if [ $brc -eq 0 ]; then echo "CONTROL (no break): $msg"; else echo "CONTROL (no break): *** FAILED: $msg ***"; escaped=$((escaped+1)); fi
}
S=src/GarnetAccel.cpp
D=src/garnet_accel_display_impl.inc
P=src/garnetaccel_pure.h
control
# ---- kill switch ----
plant 1 $S "ORDERING: the kill switch is checked AFTER the PCI provider check in probe" '	GARNET_AUX_ENTER(nullptr);
	if (!garnet_provider_is_pci(provider)) return nullptr;      // IOPCIDevice provider only (no IOPCIFamily link)' '	if (!garnet_provider_is_pci(provider)) return nullptr;      // IOPCIDevice provider only (no IOPCIFamily link)
	GARNET_AUX_ENTER(nullptr);'
plant 2 $S "newEventMachine has no kill switch" '	GARNET_AUX_ENTER(nullptr);
	return OSTypeAlloc(GarnetEventMachine);' '	return OSTypeAlloc(GarnetEventMachine);'
plant 3 $S "populateAccelConfig has no kill switch" '	GARNET_AUX_ENTER_V();
	uint8_t *c = (uint8_t *)cfg;' '	uint8_t *c = (uint8_t *)cfg;'
plant 4 $P "the kill switch is inverted" 'return !(argPresent && argValue == 0u);' 'return (argPresent && argValue == 0u);'
plant 5 $S "the kill switch reads another boot-arg" 'PE_parse_boot_argn("garnet-aux",' 'PE_parse_boot_argn("garnet-auxx",'
plant 6 $S "a second boot-arg is read" '	return aux_enabled(present, v);' '	uint32_t w = 0; (void)PE_parse_boot_argn("garnet-other", &w, sizeof(w));
	return aux_enabled(present, v);'
plant 7 $S "the createKernelGPUTask factory has no kill switch" '	GARNET_AUX_ENTER(nullptr);
	GarnetTask *t = OSTypeAlloc(GarnetTask);
	if (!t) return nullptr;
	if (!t->setup(this, 1u))' '	GarnetTask *t = OSTypeAlloc(GarnetTask);
	if (!t) return nullptr;
	if (!t->setup(this, 1u))'
# ---- the layout gate (fail-open directions) ----
plant 8 $P "FAIL-OPEN: an inherited slot that differs from the family is accepted" '} else if (ours[i] != fam[i]) {' '} else if (false) {'
plant 9 $P "FAIL-OPEN: an override outside our text is accepted" '            if (ours[i] < textLo || ours[i] >= textHi) { r.v = kGateOverrideOutside;' '            if (false) { r.v = kGateOverrideOutside;'
plant 10 $P "FAIL-OPEN: the zero terminator is not required (an extra virtual passes)" '    if (ours[nslots] != 0) { r.v = kGateNoTerminator;' '    if (false) { r.v = kGateNoTerminator;'
plant 11 $P "FAIL-OPEN: a NULL family slot is not refused" '        if (fam[i] == 0) { r.v = kGateFamilyNull; r.slot = i; return r; }
' ''
plant 12 $P "an override equal to the family slot is accepted" '            if (ours[i] == fam[i]) { r.v = kGateOverrideIsFamily;' '            if (false) { r.v = kGateOverrideIsFamily;'
plant 13 $P "FAIL-OPEN: zero slots is a vacuous PASS" '    if (nslots == 0) { r.v = kGateEmpty; return r; }
' ''
plant 14 $P "the gate stops after the first slot" '    for (uint32_t i = 0; i < nslots; ++i) {' '    for (uint32_t i = 0; i < 1 && i < nslots; ++i) {'
plant 15 $P "the class size check accepts any size" 'inline bool size_ok(uint32_t have, uint32_t want) { return have == want; }' 'inline bool size_ok(uint32_t have, uint32_t want) { return have != 0 || want == 0; }'
plant 16 $S "probe does not run the layout gate" '	if (!garnet_layout_gate()) return nullptr;                  // fail closed' '	(void)garnet_layout_gate;'
plant 17 $S "start does not require the gate" '	if (!gOps || !driver || !garnet_provider_is_pci(provider) || gGateState != 1) return false;' '	if (!gOps || !driver || !garnet_provider_is_pci(provider)) return false;'
plant 18 $S "probe accepts any provider (non-PCI)" '	if (!garnet_provider_is_pci(provider)) return nullptr;      // IOPCIDevice provider only (no IOPCIFamily link)
' ''
plant 19 $S "the gate result is not cached fail-closed (a FAIL is retried as unchecked)" '	OSCompareAndSwap(0, ok ? 1 : 2, &gGateState);' '	OSCompareAndSwap(0, 1, &gGateState);'
# ---- ops ----
plant 20 $P "the ops ABI is not checked" 'if (o->abi < GARNET_METAL_ABI_MIN) return kOpsAbi;' ';'
plant 21 $P "a too-small ops table is accepted" '    if (o->size < mySize) return kOpsSize;' '    if (o->size < 8) return kOpsSize;'
plant 22 $P "the task_window hook may be missing" ' || !o->stamp_va || !o->task_window) return kOpsMissing;' ' || !o->stamp_va) return kOpsMissing;'
plant 23 $P "the magic is not checked" '    if (o->magic != GARNET_METAL_OPS_MAGIC) return kOpsMagic;
' ''
plant 24 $P "FAIL-OPEN: a refused config is kept" 'inline bool config_keep(bool opsOk, int rc) { return opsOk && rc == 0; }' 'inline bool config_keep(bool opsOk, int rc) { (void)rc; return opsOk; }'
plant 25 $P "FAIL-OPEN: the factory mask is ignored" 'inline bool factory_allowed(bool opsOk, uint32_t mask, uint32_t bit) { return opsOk && (mask & bit) != 0u; }' 'inline bool factory_allowed(bool opsOk, uint32_t mask, uint32_t bit) { (void)mask; (void)bit; return opsOk; }'
plant 26 $P "the memory-map hook result is ignored" 'inline bool mm_result(bool opsOk, bool haveHook, int rc) { return opsOk && haveHook && rc == 0; }' 'inline bool mm_result(bool opsOk, bool haveHook, int rc) { (void)rc; return opsOk && haveHook; }'
plant 28 $S "the sys-memory factory ignores the bring-up kext's mask" '	return ok ? OSTypeAlloc(GarnetSysMemory) : nullptr;' '	return OSTypeAlloc(GarnetSysMemory);'
plant 29 $S "ops are fetched with waitForFunction=true" 'callPlatformFunction(fn, /*waitForFunction=*/false, (void *)&o, nullptr, nullptr, nullptr);
	fn->release();
	if (rc != kIOReturnSuccess) { GARNET_LOG' 'callPlatformFunction(fn, /*waitForFunction=*/true, (void *)&o, nullptr, nullptr, nullptr);
	fn->release();
	if (rc != kIOReturnSuccess) { GARNET_LOG'
plant 119 $D "the display ops are fetched with waitForFunction=true" 'callPlatformFunction(fn, /*waitForFunction=*/false, (void *)&o, nullptr, nullptr, nullptr);
	fn->release();
	return rc == kIOReturnSuccess ? o : nullptr;' 'callPlatformFunction(fn, /*waitForFunction=*/true, (void *)&o, nullptr, nullptr, nullptr);
	fn->release();
	return rc == kIOReturnSuccess ? o : nullptr;'
plant 30 $S "an unacceptable ops table is kept" '	if (v != kOpsOk) { GARNET_LOG("ops: refused (verdict %u)", (unsigned)v); return nullptr; }' '	if (v != kOpsOk) { GARNET_LOG("ops: refused (verdict %u)", (unsigned)v); }'
# ---- event machine ----
plant 31 $P "the stamp base is set even when Fast2 init failed" '    if (!superInitOk) return p;
' ''
plant 32 $P "the stamp base is set without a stamp VA" '    if (!haveStampVA) return p;
' ''
plant 33 $S "ORDERING: Fast2::init runs AFTER the stamp base" '	const bool sup = IOAccelEventMachineFast2::init(accel, n, timeout);          // FIRST (MUST-FIX 2)' '	const bool sup = true;' '	garnet_trace(GARNET_TR_EM_INIT, p.ok, sup);' '	IOAccelEventMachineFast2::init(accel, n, timeout); garnet_trace(GARNET_TR_EM_INIT, p.ok, sup);'
plant 34 $S "the accelerator is not identity-checked in the event machine" '	GarnetAccelerator *na = OSDynamicCast(GarnetAccelerator, accel);' '	GarnetAccelerator *na = (GarnetAccelerator *)accel;'
# ---- thin ----
plant 35 $S "a config literal creeps into the aux kext" '// ---- state (one accelerator per boot)' '// the config stores 0x480000 here would be a decision that belongs in the bring-up kext
// ---- state (one accelerator per boot)'
plant 36 $S "the aux kext allocates the stamp page itself" '// ---- ops acquisition' '// IOBufferMemoryDescriptor::inTaskWithPhysicalMask here would be a decision that belongs in the bring-up kext
// ---- ops acquisition'
plant 37 $S "a leaf class introduces a virtual" 'class GarnetTask : public IOAccelTask {
	OSDeclareDefaultStructors(GarnetTask)
public:' 'class GarnetTask : public IOAccelTask {
	OSDeclareDefaultStructors(GarnetTask)
public:
	virtual void extra();'
plant 38 $S "the aux kext writes a register" '	uint8_t *cfg = (uint8_t *)this + 0xc88;' '	uint8_t *cfg = (uint8_t *)this + 0xc88; (void)"WREG32";'
plant 39 $S "the aux kext gains a PCI call" '	if (!o || !link_usable(o)) { if (drv) drv->release(); return nullptr; }
	// Static config check' '	if (!o || !link_usable(o)) { if (drv) drv->release(); return nullptr; }
	(void)"configWrite";
	// Static config check'
plant 40 $S "a log line per event" 'static inline void garnet_trace(' 'static inline void garnet_log_all() { GARNET_LOG("a"); GARNET_LOG("b"); GARNET_LOG("c"); GARNET_LOG("d"); GARNET_LOG("e"); GARNET_LOG("f"); }
static inline void garnet_trace('
# ---- personality / identity ----
plant 41 tests/../Info.plist "the personality reverts to GarnetMetalNub" '<string>IOPCIDevice</string>' '<string>GarnetMetalNub</string>'
plant 42 Info.plist "an IOResources personality (runs at every boot)" '<key>IOProbeScore</key>' '<key>IOResourceMatch</key>
			<string>IOKit</string>
			<key>IOProbeScore</key>'
plant 43 Info.plist "the version is not bumped (one field)" '<key>CFBundleVersion</key>
	<string>0.2.0</string>' '<key>CFBundleVersion</key>
	<string>0.0.3</string>'
plant 44 src/kmod_info.c "kmod version differs from the plist" 'KMOD_EXPLICIT_DECL(org.garnet.accel, "0.2.0", _start, _stop)' 'KMOD_EXPLICIT_DECL(org.garnet.accel, "0.0.3", _start, _stop)'
plant 45 Info.plist "another bundle id (would need a new Allow approval)" '<string>org.garnet.accel</string>
	<key>CFBundleInfoDictionaryVersion</key>' '<string>org.garnet.accel2</string>
	<key>CFBundleInfoDictionaryVersion</key>'
plant 46 Info.plist "IOMatchCategory changes" '<key>IOMatchCategory</key>
			<string>IOAccelerator</string>' '<key>IOMatchCategory</key>
			<string>IOFramebuffer</string>'
plant 47 Info.plist "the kext is required at boot" '<key>OSBundleLibraries</key>' '<key>OSBundleRequired</key>
	<string>Local-Root</string>
	<key>OSBundleLibraries</key>'
plant 48 src/GarnetMetalOps.h "the ops header differs from the bring-up kext's copy" '#define GARNET_METAL_ABI              6u' '#define GARNET_METAL_ABI              6u
/* drift */'
plant 49 Makefile "make does not run the gates" 'python3 gates/gate_link.py $(EXEC) $(BUILD)/accel.o
	python3 gates/layout_gate_host.py $(EXEC)' 'true'
plant 50 Makefile "make does not run the host twin" '	python3 gates/layout_gate_host.py $(EXEC)' '	true'

plant 51 $S "populateAccelConfig blanks the name to NULL again (get_name would fault)" 'c[i] = (uint8_t)(np >> (8 * i));' 'c[i] = 0;'
plant 52 $S "a refused config does not tear the device down (start would go on)" '		if (ctx && gOps) { gOps->device_close(ctx); }
' ''
plant 53 $P "a NEWER ops abi is refused (the bring-up kext could not grow the table)" 'if (o->abi < GARNET_METAL_ABI_MIN) return kOpsAbi;' 'if (o->abi != GARNET_METAL_ABI_MIN) return kOpsAbi;'
plant 54 $S "the hook is used without its cap bit" '!gOps->vhook || !cap_has(gOps, GARNET_CAP_VHOOK)' '!gOps->vhook'
plant 55 $S "any non-zero hook return counts as handled" 'gOps->vhook(gCtx, cls, slot, self, a, n, r) == 1' 'gOps->vhook(gCtx, cls, slot, self, a, n, r) != 0'
plant 56 $P "the gate window ignores kmod_info" 'if (kaddr != 0 && ksize != 0 && anchor >= kaddr' 'if (false && anchor >= kaddr'
plant 57 $P "the family vtable length is not checked" '    if (fam[nslots] != 0) { r.v = kGateFamilyLonger;' '    if (false) { r.v = kGateFamilyLonger;'
plant 58 gates/gen_tramp.py "generated trampolines lose the kill switch" "ks = 'GARNET_AUX_ENTER((%s)%s);' % (ret, mode)" "ks = ''"
plant 59 gates/leaves.py "the shared user client has no base default (externalMethod would return 0)" "{266: 'base'}" "{266: 'zero'}"
plant 60 $S "the command queue subclass is always created" 'garnet_fact(this, GARNET_FACT_CMDQUEUE, 348)' 'true'
plant 61 $S "newSharedUserClient has no family fallback" '(IOAccelSharedUserClient2 *)IOGraphicsAccelerator2::newSharedUserClient()' 'nullptr'
plant 62 $S "free() forgets the global device context" 'if (gCtx == ctx) gCtx = nullptr; ctx = nullptr; stampMD = nullptr; stampVA = nullptr; }   // idempotent' 'ctx = nullptr; stampMD = nullptr; stampVA = nullptr; }   // idempotent'

# ---- aux 0.0.3: the display pipe (A1-A6; the decisions A7 of the host test) ----
plant 63 $P "an OLD ops table (abi 1) is treated as display ON" 'return o && o->abi >= 2u && o->size >= GARNET_METAL_OPS_V2 &&' 'return o && o->size >= GARNET_METAL_OPS_V2 &&'
plant 64 $P "a 120-byte ops table is read past its end (the size is not checked)" 'return o && o->abi >= 2u && o->size >= GARNET_METAL_OPS_V2 &&' 'return o && o->abi >= 2u &&'
plant 65 $P "display ON without the flag the bring-up kext latched" '(o->disp_flags & GARNET_DISP_F_ON) != 0u && o->disp_hook != nullptr;' 'o->disp_hook != nullptr;'
plant 66 $P "display ON without a display hook (a NULL call)" '(o->disp_flags & GARNET_DISP_F_ON) != 0u && o->disp_hook != nullptr;' '(o->disp_flags & GARNET_DISP_F_ON) != 0u;'
plant 70 $P "newDisplayPipe picks our pipe although the allocation failed (would return NULL)" 'return (dispOn && allocated) ? kPipeOurs : kPipeFamily;' 'return dispOn ? kPipeOurs : kPipeFamily;'
plant 71 $P "newDisplayPipe picks our pipe with display OFF" 'return (dispOn && allocated) ? kPipeOurs : kPipeFamily;' 'return allocated ? kPipeOurs : kPipeFamily;'
plant 72 $S "newDisplayPipe has no family fallback (a failed allocation returns NULL)" '	IOAccelDisplayPipe *p = ours ? (IOAccelDisplayPipe *)mine : IOGraphicsAccelerator2::newDisplayPipe();' '	IOAccelDisplayPipe *p = (IOAccelDisplayPipe *)mine;'
plant 73 $S "newDisplayPipe has no kill switch" '	GARNET_AUX_ENTER(IOGraphicsAccelerator2::newDisplayPipe());
' ''
plant 74 $S "the display hook is asked with display OFF" '	if (!gCtx || !disp_enabled(gOps)) return false;
	return gOps->disp_hook(' '	if (!gCtx) return false;
	return gOps->disp_hook('
plant 75 $S "the display trampolines ask the generic vhook" 'return gOps->disp_hook(gCtx, cls, slot, self, a, n, r) == 1;' 'return gOps->vhook(gCtx, cls, slot, self, a, n, r) == 1;'
plant 78 $S "slot 277 has no kill switch" '	GARNET_AUX_ENTER((uint64_t)0);
	uint64_t a[6] = { (uint64_t)(uintptr_t)txn' '	uint64_t a[6] = { (uint64_t)(uintptr_t)txn'
plant 79 $S "slot 277 falls back to the wrong family slot" 'garnet_ztvfam_IOAccelDisplayPipe[2 + 277]' 'garnet_ztvfam_IOAccelDisplayPipe[2 + 276]'
plant 80 gates/leaves.py "the display trampolines are generated against the generic vhook" "{267: 'base', 278: 'base', 279: 'base'}, 'garnet_disp_vhook')" "{267: 'base', 278: 'base', 279: 'base'})"
plant 81 gates/leaves.py "dynamic expected_slots() is replaced with a hardcoded slot constant" "def expected_slots(classes_map):" "EXPECT_SLOTS = 2064
def _disabled_expected_slots(classes_map):"
plant 82 gates/leaves.py "slot 277 is generated instead of hand written (its declaration is a placeholder)" "HAND = {'GarnetEventMachine': [35], 'GarnetDisplayPipe': [277]}" "HAND = {'GarnetEventMachine': [35]}"

# ---- aux 0.0.4 (M5): GarnetFramebuffer ----
plant 83 $D 'GarnetFramebuffer::start has no kill switch' 'bool GarnetFramebuffer::start(IOService *provider) {
	GARNET_AUX_ENTER(false);
' 'bool GarnetFramebuffer::start(IOService *provider) {
'
plant 84 $D 'the framebuffer starts with garnet-metal-ws present' 'fb_start_verdict(garnet_aux_on(), metalWs, isNub, layoutOk, ov, rc, sv)' 'fb_start_verdict(garnet_aux_on(), false, isNub, layoutOk, ov, rc, sv)'
plant 85 $D 'the framebuffer starts under any provider' 'fb_start_verdict(garnet_aux_on(), metalWs, isNub, layoutOk, ov, rc, sv)' 'fb_start_verdict(garnet_aux_on(), metalWs, true, layoutOk, ov, rc, sv)'
plant 86 $D 'the framebuffer ignores the ops verdict' 'fb_start_verdict(garnet_aux_on(), metalWs, isNub, layoutOk, ov, rc, sv)' 'fb_start_verdict(garnet_aux_on(), metalWs, isNub, layoutOk, (uint32_t)GARNET_DOV_OK, rc, sv)'
plant 87 $D 'the framebuffer does not validate the snapshot' 'const uint32_t sv = rc == 0 ? fb_snap_for_index_ops(o, &s, pidx) : (uint32_t)GARNET_DSV_NULL;' 'const uint32_t sv = (uint32_t)GARNET_DSV_OK;'
plant 88 $D 'the framebuffer starts even when the verdict refuses' '	if (v != kFbStartOk) return false;
' '	if (false) return false;
'
plant 89 $D 'getApertureRange serves any aperture' 'fb_aperture(&snap, aperture == kIOFBSystemAperture, &phys, &len)' 'fb_aperture(&snap, true, &phys, &len)'
plant 90 $S 'isConsoleDevice is overridden (the monitor B would become the console)' '	bool start(IOService *provider) override;
	IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;' '	bool start(IOService *provider) override;
	bool isConsoleDevice() override { return true; }
	IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;'
plant 91 $S 'the framebuffer declares a new virtual' '	void initForPM();                 // RDNA4FB' '	virtual void initForPM();                 // RDNA4FB'
plant 92 $D 'initForPM lacks the system-sleep veto' '	for (auto &state : powerStates) {
		if (s3OptIn) state.capabilityFlags &= ~static_cast<IOPMPowerFlags>(kIOPMPreventSystemSleep);
		else state.capabilityFlags |= kIOPMPreventSystemSleep;
	}
' ''
plant 93 $D 'setAttribute(power) is left to super' '	if (!fb_power_attr((uint32_t)attribute)) return IOFramebuffer::setAttribute(attribute, value);
' '	return IOFramebuffer::setAttribute(attribute, value);
'
plant 94 $P 'the cursor attribute reports a hardware cursor' 'if (attribute == kFbAttrCursor) { r.rc = kFbRcSuccess; r.hasValue = true; r.value = 0u; }' 'if (attribute == kFbAttrCursor) { r.rc = kFbRcSuccess; r.hasValue = true; r.value = 1u; }'
plant 95 $P 'the pixel masks are swapped (BGR)' 'o->masks[0] = 0x00FF0000u; o->masks[1] = 0x0000FF00u; o->masks[2] = 0x000000FFu;' 'o->masks[0] = 0x000000FFu; o->masks[1] = 0x0000FF00u; o->masks[2] = 0x00FF0000u;'
plant 96 $P 'the pixel format string is BGR' 'static const char fmt[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB";' 'static const char fmt[] = "--------BBBBBBBBGGGGGGGGRRRRRRRR";'
plant 97 $P 'the row bytes are width x 3' 'o->bytesPerRow = s->pitchBytes;' 'o->bytesPerRow = s->w * 3u;'
plant 98 $P 'setDisplayMode accepts depth 1' 'return mode == kFbModeId && depth == 0u; }' 'return mode == kFbModeId && depth <= 1u; }'
plant 99 $P 'any aperture is served' 'if (!s || !phys || !len || !systemAperture || s->aperPhys == 0u || s->aperLen == 0u) return false;' 'if (!s || !phys || !len || s->aperPhys == 0u || s->aperLen == 0u) return false;'
plant 100 $P 'start verdict: the provider is judged before garnet-metal-ws' '    if (metalWsPresent) return kFbStartMetalWs;
    if (!providerIsNub) return kFbStartNotNub;' '    if (!providerIsNub) return kFbStartNotNub;
    if (metalWsPresent) return kFbStartMetalWs;'
plant 101 $P 'start verdict ignores garnet-metal-ws' '    if (metalWsPresent) return kFbStartMetalWs;
' ''
plant 102 $P 'start verdict ignores the kill switch' '    if (!auxOn) return kFbStartAuxOff;
' ''
plant 103 $P 'start verdict ignores a refused snapshot hook' 'if (snapRc != 0 || snapVerdict != GARNET_DSV_OK) return kFbStartSnapshot;' 'if (snapVerdict != GARNET_DSV_OK) return kFbStartSnapshot;'
plant 104 $P 'HLDDC sense succeeds without an EDID' 'r.rc = (s && s->edidLen != 0u) ? kFbRcSuccess : kFbRcUnsupported;' 'r.rc = kFbRcSuccess;'
plant 105 $P 'the DDC blocks are 0-based' '*src = s->edid + (uint64_t)(blockNumber - 1u) * kFbDdcBlock;' '*src = s->edid + (uint64_t)blockNumber * kFbDdcBlock;'
plant 106 $P 'the mode reports 60.00 Hz' 'o->refresh1616 = s->refresh1616;' 'o->refresh1616 = 60u << 16;'
plant 107 Info.plist 'the framebuffer personality has no IOPropertyMatch' '			<key>IOPropertyMatch</key>
			<dict>
				<key>GarnetDisplayIndex</key>
				<integer>1</integer>
			</dict>
' ''
plant 108 Info.plist 'the framebuffer personality matches a PCI device' '			<key>IOProviderClass</key>
			<string>GarnetDisplayNub</string>
			<key>IOPropertyMatch</key>
			<dict>
				<key>GarnetDisplayIndex</key>
				<integer>1</integer>' '			<key>IOProviderClass</key>
			<string>IOPCIDevice</string>
			<key>IOPropertyMatch</key>
			<dict>
				<key>GarnetDisplayIndex</key>
				<integer>1</integer>'
plant 168 Info.plist 'the monitor A personality matches a PCI device' '			<key>IOProviderClass</key>
			<string>GarnetDisplayNub</string>
			<key>IOPropertyMatch</key>
			<dict>
				<key>GarnetDisplayIndex</key>
				<integer>2</integer>' '			<key>IOProviderClass</key>
			<string>IOPCIDevice</string>
			<key>IOPropertyMatch</key>
			<dict>
				<key>GarnetDisplayIndex</key>
				<integer>2</integer>'
plant 111 INSTALL.md 'INSTALL.md recommends kmutil install --update-all' 'NEVER `kmutil install --update-all` (see step 4b).' 'Run `kmutil install --update-all` (see step 4b).'
plant 112 gates/leaves.py 'the framebuffer'\''s override list forgets getDDCBlock' 'FB_EXTRA = [184, 310, 311, 319, 322, 325, 326, 330, 331, 332, 344, 345]' 'FB_EXTRA = [184, 310, 311, 319, 322, 325, 326, 330, 331, 332, 344]'
plant 114 gates/leaves.py 'the framebuffer leaf is not gated' '    ('\''GarnetFramebuffer'\'',   '\''IOFramebuffer'\'',            FB_EXTRA),
' ''
plant 115 $D 'getDDCBlock serves any block type' 'blockType == kIODDCBlockTypeEDID' 'true'
plant 116 $D 'setDisplayMode accepts everything' '	return (depth >= 0 && fb_mode_ok((uint32_t)displayMode, (uint32_t)depth)) ? kIOReturnSuccess : kIOReturnUnsupported;      // only (1, 0)' '	return kIOReturnSuccess;'
plant 117 $D 'enableController does not register power management' '	initForPM();
	if (dops && dops->trace) dops->trace(GARNET_DTR_ENABLE' '	if (dops && dops->trace) dops->trace(GARNET_DTR_ENABLE'
plant 118 $D 'getStartupDisplayMode answers mode 0' '	if (displayMode) *displayMode = (IODisplayModeID)kFbModeId;      // the base getter returns 0xE00002C7' '	if (displayMode) *displayMode = 0;      // the base getter returns 0xE00002C7'

plant 120 $D "the framebuffer starts without running the layout gate (on an fb2 boot no accelerator probe ever runs it)" 'const bool layoutOk = !metalWs && isNub && garnet_layout_gate();' 'const bool layoutOk = !metalWs && isNub;'
plant 121 $D "the framebuffer ignores the layout gate's verdict" 'fb_start_verdict(garnet_aux_on(), metalWs, isNub, layoutOk, ov, rc, sv)' 'fb_start_verdict(garnet_aux_on(), metalWs, isNub, true, ov, rc, sv)'
plant 122 $P "start verdict ignores the layout gate" '    if (!layoutOk) return kFbStartLayout;
' ''
plant 123 $P "start verdict judges the layout gate before the provider" '    if (!providerIsNub) return kFbStartNotNub;
    if (!layoutOk) return kFbStartLayout;' '    if (!layoutOk) return kFbStartLayout;
    if (!providerIsNub) return kFbStartNotNub;'

# ---- aux 0.0.5 (G6): the 'GRNT' user client on the accelerator (slot 239) ----
L=gates/leaves.py
plant 130 $S "AN 'GRNT' OPEN FALLS THROUGH TO THE FAMILY when the plan says unsupported (the family would hand out a generic IOAccelContext2)" '	if (plan != kNucNative) return kIOReturnUnsupported;' '	if (plan != kNucNative) return IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler);'
plant 131 $P "nuc_plan: an unusable 'GRNT' (kill switch, gate, device, table) is the family's" '    if (!auxOn || !gatePass || !haveDevice || !native_open_usable(o)) return kNucUnsupported;' '    if (!auxOn || !gatePass || !haveDevice || !native_open_usable(o)) return kNucFamily;'
plant 132 $S "the kill switch lets an 'GRNT' open through to the family" 'GARNET_AUX_ENTER(type == GARNET_METAL_UC_GARNETN ? kIOReturnUnsupported : IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler));' 'GARNET_AUX_ENTER(IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, handler));'
plant 133 $P "AN IOReturn IS READ AS A BOOL (nuc_result): any non-zero refusal counts as handled" 'return rc != kIoSuccess ? rc : (haveClient ? kIoSuccess : kIoInternalError);' 'return rc ? kIoSuccess : (haveClient ? kIoSuccess : kIoInternalError);'
plant 134 $S "AN IOReturn IS READ AS A BOOL (the aux returns 0 = failed / 1 = handled)" '	return (IOReturn)out;' '	return (IOReturn)(out != 0 ? 0 : 1);'
plant 135 $P "native_open_usable ignores the capability bit" '    return o && o->abi >= 3u && o->size >= GARNET_METAL_OPS_V3 && cap_has(o, GARNET_CAP_NATIVE_OPEN) && o->native_open != nullptr;' '    return o && o->abi >= 3u && o->size >= GARNET_METAL_OPS_V3 && o->native_open != nullptr;'
plant 136 $P "native_open_usable does not check the table size (reads past a 144-byte table)" '    return o && o->abi >= 3u && o->size >= GARNET_METAL_OPS_V3 && cap_has(o, GARNET_CAP_NATIVE_OPEN) && o->native_open != nullptr;' '    return o && o->abi >= 3u && cap_has(o, GARNET_CAP_NATIVE_OPEN) && o->native_open != nullptr;'
plant 137 $P "native_open_usable ignores the ABI" '    return o && o->abi >= 3u && o->size >= GARNET_METAL_OPS_V3 && cap_has(o, GARNET_CAP_NATIVE_OPEN) && o->native_open != nullptr;' '    return o && o->size >= GARNET_METAL_OPS_V3 && cap_has(o, GARNET_CAP_NATIVE_OPEN) && o->native_open != nullptr;'
plant 138 $S "the hook is called without a live device" 'nuc_plan(type, true, gGateState == 1, gOps, ctx != nullptr && ctx == gCtx)' 'nuc_plan(type, true, gGateState == 1, gOps, true)'
plant 139 $S "the hook is called although the layout gate did not pass" 'nuc_plan(type, true, gGateState == 1, gOps, ctx != nullptr && ctx == gCtx)' 'nuc_plan(type, true, true, gOps, ctx != nullptr && ctx == gCtx)'
plant 140 $S "the hook gets no accelerator identity" 'gOps->native_open(ctx, this, (void *)owningTask' 'gOps->native_open(ctx, nullptr, (void *)owningTask'
plant 141 $S "*handler is written on a refusal" '	if (out == kIoSuccess) *handler = uc;
	else if (uc) { uc->release(); uc = nullptr; }' '	*handler = uc;'
plant 142 $L "slot 239 is not in the expected override list" "[183, 184, 18, 322, 348, 329, 239, 238, 336])" "[183, 184, 18, 322, 348, 329, 238, 336])"
plant 143 $P "the type constant is not 'GRNT'" 'if (type != GARNET_METAL_UC_GARNETN) return kNucFamily;' 'if (type != 0x47524E55u) return kNucFamily;'
plant 144 Info.plist "the short version stays 0.0.4" '<key>CFBundleShortVersionString</key>
	<string>0.2.0</string>' '<key>CFBundleShortVersionString</key>
	<string>0.0.4</string>'
plant 145 INSTALL.md "the install path is the old one" '/Library/Extensions/GarnetAccel-0.0.5.kext && sudo chown' '/Library/Extensions/GarnetAccel-0.0.4.kext && sudo chown'
plant 146 INSTALL.md "the 0.0.5 section suggests kmutil install --update-all" '    Kill switch at any time: boot-arg `garnet-aux=0` (a '"'"'GRNT'"'"' open on the accelerator then returns kIOReturnUnsupported).' '    sudo kmutil install --update-all'
plant 147 src/GarnetMetalOps.h "the ops header drifts from the bring-up copy (a changed offset comment)" '/* 208 */
};' '/* 212 */
};'
plant 148 $S "newUserClient forgets to set the trace (the open leaves no line)" '	garnet_trace(GARNET_TR_NATIVE_OPEN, (uint64_t)(uint32_t)out, (uint64_t)(uintptr_t)uc);
' ''
plant 149 $S "a NULL handler is dereferenced after the plan said native" '	if (!handler) return kIOReturnBadArgument;
	IOUserClient *uc = nullptr;' '	IOUserClient *uc = nullptr;'

# ---- aux 0.0.6 (Run B): the monitor A as display index 2 (a second personality of the same class; ops ABI 2; the per-index geometry)
plant 150 $D 'the framebuffer does not read its nub index (the snapshot is judged for any index)' 'const uint32_t sv = rc == 0 ? fb_snap_for_index_ops(o, &s, pidx) : (uint32_t)GARNET_DSV_NULL;' 'const uint32_t sv = rc == 0 ? garnetdisp_snap_valid(&s) : (uint32_t)GARNET_DSV_NULL;'
plant 151 $D 'the ops check ignores the index (an ABI-1 bring-up kext could serve the monitor A)' 'layoutOk ? garnetdisp_ops_check_for(o, pidx)' 'layoutOk ? garnetdisp_ops_check(o)'
plant 152 src/garnetaccel_pure.h 'the snapshot may carry another index than its nub' 'return s->index == providerIndex ? (uint32_t)GARNET_DSV_OK : (uint32_t)GARNET_DSV_INDEX;' 'return (uint32_t)GARNET_DSV_OK;'
plant 153 src/garnetaccel_pure.h 'any provider index is accepted' 'value >= GARNET_DISP_INDEX && value <= GARNET_DISP_INDEX_MAX' 'value != 0'
plant 154 src/GarnetDisplayOps.h 'the shared validator accepts any aperture length' 's->pixHz != g.pixHz || s->aperLen != g.aperLen) return GARNET_DSV_GEOMETRY;' 's->pixHz != g.pixHz) return GARNET_DSV_GEOMETRY;'
plant 155 src/GarnetDisplayOps.h 'the monitor A geometry has another refresh (not exactly 60 Hz)' '#define GARNET_DISPA_REFRESH1616 0x3C0000u' '#define GARNET_DISPA_REFRESH1616 0x3BFFFFu'
plant 156 src/GarnetDisplayOps.h 'the monitor A geometry keeps the monitor B DDC line' 'g->otg = GARNET_DISPA_OTG; g->ddcLine = GARNET_DISPA_DDC_LINE;' 'g->otg = GARNET_DISPA_OTG; g->ddcLine = GARNET_DISP_DDC_LINE;'
plant 157 src/GarnetDisplayOps.h 'an ABI-1 table is accepted for index 2' 'return o->abi >= GARNET_DISP_ABI_MULTI ? GARNET_DOV_OK : GARNET_DOV_ABI;' 'return GARNET_DOV_OK;'
plant 158 src/GarnetDisplayOps.h 'the monitor B row is changed (the pitch)' 'g->w = GARNET_DISP_W; g->h = GARNET_DISP_H; g->pitchBytes = GARNET_DISP_PITCH;' 'g->w = GARNET_DISP_W; g->h = GARNET_DISP_H; g->pitchBytes = GARNET_DISPA_PITCH;'
plant 159 Info.plist 'the monitor A personality matches index 1 (two framebuffers on one nub)' '<key>GarnetDisplayIndex</key>
				<integer>2</integer>' '<key>GarnetDisplayIndex</key>
				<integer>1</integer>'
plant 160 Info.plist 'the monitor A personality is missing' '<key>GarnetFramebuffer2</key>' '<key>GarnetFramebufferX</key>'
plant 161 Info.plist 'the monitor A personality is another class' '<key>GarnetFramebuffer2</key>
		<dict>
			<key>CFBundleIdentifier</key>
			<string>org.garnet.accel</string>
			<key>IOClass</key>
			<string>GarnetFramebuffer</string>' '<key>GarnetFramebuffer2</key>
		<dict>
			<key>CFBundleIdentifier</key>
			<string>org.garnet.accel</string>
			<key>IOClass</key>
			<string>GarnetAccelerator</string>'
plant 162 INSTALL.md 'the 0.0.6 install path is the old one' '/Library/Extensions/GarnetAccel-0.0.6.kext && sudo chown' '/Library/Extensions/GarnetAccel-0.0.5.kext && sudo chown'
plant 163 INSTALL.md 'the 0.0.6 section suggests kmutil install --update-all' '    Kill switch at any time: boot-arg `garnet-aux=0` (both framebuffers refuse to start). The framebuffers also refuse to start with boot-arg garnet-metal-ws present.' '    sudo kmutil install --update-all'
plant 164 $D 'the framebuffer class hard-wires the monitor B mode' 'info->nominalWidth = m.w;' 'info->nominalWidth = 2560;'
plant 165 $D 'the framebuffer class hard-wires the monitor B aperture' 'IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOPhysicalLength)len);      // a fresh instance' 'IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOPhysicalLength)14745600ull);      // a fresh instance'
plant 166 src/garnetaccel_pure.h 'the pixel format hard-wires the monitor B pitch' 'o->bytesPerRow = s->pitchBytes;' 'o->bytesPerRow = 10240u;'
plant 167 src/GarnetDisplayOps.h 'the aux copy of the ops header differs from the bring-up one' '#define GARNET_DISPA_PITCH       7680u' '#define GARNET_DISPA_PITCH       7681u'

# ---- aux 0.0.7 (M6 Stage 1a, R1): the garnet-m6 latch lifts the metal-ws refusal and only that
plant 168 src/garnetaccel_pure.h 'the metal-ws refusal ignores the M6 latch' 'constexpr bool fb_metal_ws_blocks(bool metalWsPresent, bool m6On) { return metalWsPresent && !m6On; }' 'constexpr bool fb_metal_ws_blocks(bool metalWsPresent, bool m6On) { (void)m6On; return metalWsPresent; }'
plant 169 src/garnetaccel_pure.h 'the M6 latch is on for any value' 'constexpr bool m6_on(bool present, uint32_t value) { return present && value == 1u; }' 'constexpr bool m6_on(bool present, uint32_t value) { (void)value; return present; }'
plant 170 $D 'start judges metal-ws without the M6 latch' 'const bool metalWs = fb_metal_ws_blocks(metalWsArg, m6On);' 'const bool metalWs = metalWsArg; (void)m6On;'
plant 171 $D 'start never refuses on metal-ws (latch or not)' 'const bool metalWs = fb_metal_ws_blocks(metalWsArg, m6On);' 'const bool metalWs = false; (void)metalWsArg; (void)m6On;'
plant 172 $D 'the M6 latch is read under a wrong name' 'PE_parse_boot_argn("garnet-m6", &m6v, sizeof(m6v))' 'PE_parse_boot_argn("garnet-m6x", &m6v, sizeof(m6v))'
plant 173 src/garnetaccel_pure.h 'the metal-ws refusal is inverted under the latch' 'return metalWsPresent && !m6On; }' 'return metalWsPresent && m6On; }'
plant 174 INSTALL.md 'the 0.0.7 install path is the old one' '/Library/Extensions/GarnetAccel-0.0.7.kext && sudo chown' '/Library/Extensions/GarnetAccel-0.0.6.kext && sudo chown'
plant 175 src/kmod_info.c 'kmod_info still says 0.0.6' '"0.2.0"' '"0.0.6"'
plant 176 $D 'the M6 latch is read twice in start' 'const bool metalWs = fb_metal_ws_blocks(metalWsArg, m6On);' 'const bool metalWs = fb_metal_ws_blocks(metalWsArg, m6On); uint32_t m6w = 0; (void)PE_parse_boot_argn("garnet-m6", &m6w, sizeof(m6w));'
plant 177 INSTALL.md 'the 0.0.7 section suggests kmutil install --update-all' '    Kill switch at any time: boot-arg `garnet-aux=0` (both framebuffers refuse to start). With garnet-m6=1 they START' '    sudo kmutil install --update-all
    Kill switch at any time: boot-arg `garnet-aux=0` (both framebuffers refuse to start). With garnet-m6=1 they START'

# ---- direct-PCI ABI 4 link, birth-arming, and metal_ws_on ----
plant 178 $S "start calls registerService before pre_register" '	const int32_t rc = gOps->pre_register(gCtx, this);
	garnet_trace(GARNET_TR_PRE_REGISTER, (uint64_t)(uint32_t)rc, (uint64_t)(uintptr_t)this);
	const StartPlan p = start_plan(true, rc);
	if (p.unwind) { IOGraphicsAccelerator2::stop(provider); garnet_trace(GARNET_TR_STARTED, 0, (uint64_t)(uintptr_t)this); return false; }
	uint32_t glv = 0u;
	if (gl_enabled(PE_parse_boot_argn("garnet-gl", &glv, sizeof(glv)), glv))
		setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	else
		removeProperty("IOGLBundleName");
	registerService();' '	registerService();
	const int32_t rc = gOps->pre_register(gCtx, this);
	garnet_trace(GARNET_TR_PRE_REGISTER, (uint64_t)(uint32_t)rc, (uint64_t)(uintptr_t)this);
	const StartPlan p = start_plan(true, rc);
	if (p.unwind) { IOGraphicsAccelerator2::stop(provider); garnet_trace(GARNET_TR_STARTED, 0, (uint64_t)(uintptr_t)this); return false; }
	uint32_t glv = 0u;
	if (gl_enabled(PE_parse_boot_argn("garnet-gl", &glv, sizeof(glv)), glv))
		setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	else
		removeProperty("IOGLBundleName");'
plant 179 $S "non-zero pre_register still registers (unwind skipped)" '	if (p.unwind) { IOGraphicsAccelerator2::stop(provider); garnet_trace(GARNET_TR_STARTED, 0, (uint64_t)(uintptr_t)this); return false; }' '	(void)p;'
plant 180 $P "start_plan registers on non-zero pre_register" '    if (preRegRc == kIoSuccess) return { true, false };' '    (void)preRegRc; return { true, false };'
plant 181 $S "probe skips link_usable" '	if (!o || !link_usable(o)) { if (drv) drv->release(); return nullptr; }' '	if (!o) { if (drv) drv->release(); return nullptr; }'
plant 182 $P "link_usable ignores ABI 4" '    return o && o->abi >= 4u && o->size >= GARNET_METAL_OPS_V4 && cap_has(o, GARNET_CAP_PRE_REGISTER) && o->pre_register != nullptr;' '    return o && o->size >= GARNET_METAL_OPS_V4 && cap_has(o, GARNET_CAP_PRE_REGISTER) && o->pre_register != nullptr;'
plant 183 $P "link_usable ignores size (reads past V3 table)" '    return o && o->abi >= 4u && o->size >= GARNET_METAL_OPS_V4 && cap_has(o, GARNET_CAP_PRE_REGISTER) && o->pre_register != nullptr;' '    return o && o->abi >= 4u && cap_has(o, GARNET_CAP_PRE_REGISTER) && o->pre_register != nullptr;'
plant 184 $P "link_usable ignores GARNET_CAP_PRE_REGISTER" '    return o && o->abi >= 4u && o->size >= GARNET_METAL_OPS_V4 && cap_has(o, GARNET_CAP_PRE_REGISTER) && o->pre_register != nullptr;' '    return o && o->abi >= 4u && o->size >= GARNET_METAL_OPS_V4 && o->pre_register != nullptr;'
plant 185 Info.plist "GarnetAccelerator personality loses IOPropertyMatch" '			<key>IOPropertyMatch</key>
			<dict>
				<key>Garnet,AccelLink</key>
				<true/>
			</dict>
' ''
plant 186 Info.plist "IOPCIPrimaryMatch drifts from Garnet.kext" '<string>0x75501002 0x75511002 0x75901002</string>' '<string>0x75501002 0x75901002</string>'
plant 187 $D "metal_ws_on reverted to presence-only" '	const bool metalWsArg = metal_ws_on(PE_parse_boot_argn("garnet-metal-ws", &wsv, sizeof(wsv)), wsv);' '	const bool metalWsArg = PE_parse_boot_argn("garnet-metal-ws", &wsv, sizeof(wsv));'
plant 188 $P "metal_ws_on treats garnet-metal-ws=0 as ON" 'constexpr bool metal_ws_on(bool present, uint32_t value) { return !present || value != 0u; }' 'constexpr bool metal_ws_on(bool present, uint32_t value) { (void)present; (void)value; return true; }'
plant 189 $S "probe drops the driver-category lookup" '	IOService *drv = garnet_copy_driver(provider);' '	IOService *drv = provider;'
plant 190 $P "gl_enabled ignores garnet-gl=0" 'constexpr bool gl_enabled(bool present, uint32_t value) { return !(present && value == 0u); }' 'constexpr bool gl_enabled(bool present, uint32_t value) { (void)present; (void)value; return true; }'
plant 191 $S "start reads wrong boot-arg for garnet-gl" 'PE_parse_boot_argn("garnet-gl",' 'PE_parse_boot_argn("garnet-glx",'
plant 192 $S "start skips removeProperty on garnet-gl=0" '	else
		removeProperty("IOGLBundleName");' ''
plant 193 $S "start publishes IOGLBundleName after registerService" '	if (gl_enabled(PE_parse_boot_argn("garnet-gl", &glv, sizeof(glv)), glv))
		setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	else
		removeProperty("IOGLBundleName");
	registerService();' '	registerService();
	if (gl_enabled(PE_parse_boot_argn("garnet-gl", &glv, sizeof(glv)), glv))
		setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
	else
		removeProperty("IOGLBundleName");'
plant 194 src/GarnetDisplayOps.h 'ABI 2 table accepts index 3 without ABI 3' 'if (index >= 3u && index <= GARNET_DISP_INDEX_MAX) return o->abi >= GARNET_DISP_ABI_DYNAMIC ? GARNET_DOV_OK : GARNET_DOV_ABI;' 'if (index >= 3u && index <= GARNET_DISP_INDEX_MAX) return GARNET_DOV_OK;'
plant 195 src/GarnetDisplayOps.h 'ABI 3 dynamic validator accepts pitch < w * 4' 'if (s->pitchBytes < s->w * 4u || (s->pitchBytes & 3u) != 0u || s->pitchBytes > 65536u) return GARNET_DSV_GEOMETRY;' 'if ((s->pitchBytes & 3u) != 0u || s->pitchBytes > 65536u) return GARNET_DSV_GEOMETRY;'

echo "plants: $total run, $escaped escaped/failed"
[ "$escaped" -eq 0 ]
