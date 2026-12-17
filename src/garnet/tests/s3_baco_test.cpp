// s3_baco_test.cpp — Host tests for ACPI S3 Deep Sleep state machine, ordered
// teardown/resume, fault quarantine, multi-display DPMS UCLK policy, and
// Runtime PM (BAMACO/BACO) interlocks and hysteresis.
#include "garnet_baco_pure.h"
#include "garnet_s3_driver_pure.h"
#include "garnet_s3_pm_pure.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void expect_u64(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s: got %#llx want %#llx\n",
                     what, (unsigned long long)got, (unsigned long long)want);
    }
}

std::string slurp(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void test_s3_state_machine_and_quarantine() {
    using namespace garnet_s3;

    S3StateMachine sm {};
    sm.configure(false);
    expect(sm.begin_suspend() == TransitionError::S3Disabled,
           "S3 disabled by default refuses suspend");

    sm.configure(true);
    expect(sm.begin_suspend() == TransitionError::FbStillPoweredOn,
           "Direct-PCI requires framebuffer power-off before GPU suspend");

    // Nominal S3 suspend -> wake cycle.
    expect(sm.on_fb_power_off() == TransitionError::Ok, "FB power-off accepted");
    expect(sm.can_gpu_suspend(), "can_gpu_suspend true once FB off");
    expect(sm.begin_suspend() == TransitionError::Ok && sm.state == S3State::Suspending,
           "begin_suspend enters Suspending");
    expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed,
           "FB power-on blocked while GPU suspending");
    expect(sm.mark_evicted() == TransitionError::Ok && sm.state == S3State::Evicted,
           "mark_evicted enters Evicted");
    expect(sm.finish_suspend() == TransitionError::Ok && sm.state == S3State::Suspended,
           "finish_suspend enters Suspended");
    expect_u64("sleepCycles == 1", sm.sleepCycles, 1u);

    expect(sm.begin_wake(false) == TransitionError::Ok && sm.state == S3State::Waking,
           "begin_wake enters Waking");
    expect(sm.mark_rebar_checked() == TransitionError::Ok && sm.state == S3State::RebarChecked,
           "mark_rebar_checked enters RebarChecked");
    expect(sm.mark_restored() == TransitionError::Ok && sm.state == S3State::Restored,
           "mark_restored enters Restored");
    expect(sm.finish_wake() == TransitionError::Ok && sm.state == S3State::Running,
           "finish_wake returns to Running");
    expect(sm.on_fb_power_on() == TransitionError::Ok, "FB power-on allowed after GPU resume");
    expect_u64("wakeCycles == 1", sm.wakeCycles, 1u);

    // OOM refusal rolls back cleanly to Running with zero data loss.
    expect(sm.on_fb_power_off() == TransitionError::Ok, "FB off for OOM test");
    expect(sm.begin_suspend() == TransitionError::Ok, "begin_suspend for OOM test");
    expect(sm.refuse_suspend_oom() == TransitionError::Ok && sm.state == S3State::Running,
           "OOM refusal restores Running cleanly");
    expect_u64("oomRefusals == 1", sm.oomRefusals, 1u);
    expect(sm.on_fb_power_on() == TransitionError::Ok, "FB power-on allowed after OOM refusal");

    // Aborted-S3 wake increments abortedCycles and recovers cleanly.
    expect(sm.on_fb_power_off() == TransitionError::Ok, "FB off for aborted S3");
    expect(sm.begin_suspend() == TransitionError::Ok &&
           sm.mark_evicted() == TransitionError::Ok &&
           sm.finish_suspend() == TransitionError::Ok,
           "suspend for aborted S3");
    expect(sm.begin_wake(true) == TransitionError::Ok && sm.abortedS3Wake,
           "aborted-S3 wake flagged");
    expect(sm.mark_rebar_checked() == TransitionError::Ok &&
           sm.mark_restored() == TransitionError::Ok &&
           sm.finish_wake() == TransitionError::Ok,
           "aborted-S3 wake finishes cleanly");
    expect_u64("abortedCycles == 1", sm.abortedCycles, 1u);
    expect(sm.on_fb_power_on() == TransitionError::Ok, "FB power-on after aborted S3");

    // Sticky terminal quarantine latch preserves initial reason.
    sm.quarantine(QuarantineReason::Pfm64WindowMismatch);
    sm.quarantine(QuarantineReason::HwResumeFailed);
    expect(sm.is_quarantined(), "quarantine latched");
    expect(sm.quarantineReason == QuarantineReason::Pfm64WindowMismatch,
           "quarantine preserves first fault reason");
    expect(sm.begin_suspend() == TransitionError::Quarantined, "quarantined refuses suspend");
    expect(sm.on_fb_power_on() == TransitionError::Quarantined, "quarantined refuses FB power-on");
}

void test_s3_ordered_teardown_and_resume() {
    using namespace garnets3;

    S3OrderValidator v {};
    v.begin_suspend();
    expect(v.record_suspend(S3SuspendStage::Display), "step 1: DCN display quiesce");
    expect(v.record_suspend(S3SuspendStage::BarrierDrain), "step 2: barrier & queue drain");
    expect(v.record_suspend(S3SuspendStage::VramEvict), "step 3: SDMA VRAM eviction");
    expect(v.record_suspend(S3SuspendStage::VcnQuiesce), "step 4: VCN quiesce");
    expect(v.record_suspend(S3SuspendStage::SdmaQuiesce), "step 5: SDMA quiesce");
    expect(v.record_suspend(S3SuspendStage::RlcCgOff), "step 6: RLC clock gating off");
    expect(v.record_suspend(S3SuspendStage::MesCpStop), "step 7: MES/CP stop");
    expect(v.record_suspend(S3SuspendStage::IhPspStop), "step 8: IH/PSP stop");
    expect(v.record_suspend(S3SuspendStage::SmuUnload), "step 9: SMU PrepareMp1ForUnload");
    expect(v.record_suspend(S3SuspendStage::IrqDisabled), "step 10: MSI disabled");
    expect(v.suspend_complete(), "ordered S3 suspend complete");

    // Out-of-order teardown fails closed immediately.
    S3OrderValidator bad {};
    bad.begin_suspend();
    expect(bad.record_suspend(S3SuspendStage::Display), "bad: display ok");
    expect(!bad.record_suspend(S3SuspendStage::SmuUnload), "skipping VCN/MES/SDMA/RLC rejected");
    expect(bad.violated && !bad.suspend_complete(), "violation latched");

    // Full ordered resume sequence.
    v.begin_resume();
    expect(v.record_resume(S3ResumeStage::PciRebarVerify), "resume 1: PCIe ReBAR verify");
    expect(v.record_resume(S3ResumeStage::Mode1Check), "resume 2: aborted-S3 Mode 1 check");
    expect(v.record_resume(S3ResumeStage::ColdPost), "resume 3: cold POST check");
    expect(v.record_resume(S3ResumeStage::PspBoot), "resume 4: PSP SOS chain");
    expect(v.record_resume(S3ResumeStage::HwResume), "resume 5: non-destructive hw_resume");
    expect(v.record_resume(S3ResumeStage::VramRestore), "resume 6: SDMA VRAM restore");
    expect(v.record_resume(S3ResumeStage::ContextRestore), "resume 7: VMID/context restore");
    expect(v.record_resume(S3ResumeStage::DisplayRestore), "resume 8: DCN display restore");
    expect(v.resume_complete(), "ordered S3 resume complete");
}

void test_runtime_pm_interlocks_and_hysteresis() {
    using namespace garnets3;

    RunPmGateInput idle {};
    idle.optInEnabled          = true;
    idle.quarantined           = false;
    idle.s3InProgress          = false;
    idle.mode                  = RunPmMode::Bamaco;
    idle.activeDisplayCount    = 0u;
    idle.liveUserBar0MmapCount = 0u;
    idle.vcnActiveSubmits      = 0u;
    idle.computeInFlight       = 0u;
    idle.inFlightSubmits       = 0u;
    idle.audioFuncPresent      = true;
    idle.audioFuncInD3         = true;
    expect(evaluate_runpm_gate(idle) == RunPmGateReason::Allow,
           "idle headless GPU with Func 1 in D3 allowed");

    // Display active (primary or secondary).
    {
        auto in = idle;
        in.activeDisplayCount = gpu_active_display_count(true, false);
        expect(evaluate_runpm_gate(in) == RunPmGateReason::DisplayActive,
               "primary display active blocks runtime PM");
        in.activeDisplayCount = gpu_active_display_count(false, true);
        expect(evaluate_runpm_gate(in) == RunPmGateReason::DisplayActive,
               "secondary HDMI display active blocks runtime PM");
        expect(!dpms_may_unpin_uclk(true, true),
               "DPMS primary off MUST NOT unpin UCLK while secondary HDMI is active");
        expect(dpms_may_unpin_uclk(true, false),
               "DPMS off unpins UCLK once all displays are blanked");
        expect(!dpms_may_unpin_uclk(false, false),
               "primary active keeps UCLK pinned");
        expect(!dpms_may_unpin_uclk(true, false, /*hwDpmsAllowed=*/false, false, false),
               "garnet-dpms=0 (no HW blank) MUST NOT unpin UCLK on lit panel");
        expect(!dpms_may_unpin_uclk(true, false, true, /*uclkForcePin=*/true, false),
               "garnet-uclk-pin=1 escape hatch MUST block DPMS UCLK unpin");
        expect(!dpms_may_unpin_uclk(true, false, true, false, /*vcnActive=*/true),
               "active VCN MUST block DPMS UCLK unpin to avoid OTG0 pstate race");
        expect(dpms_may_unpin_uclk(true, false, true, false, false),
               "DPMS off with HW blank, idle VCN, no secondary, no force-pin allows UCLK unpin");
    }

    // VCN video decode/encode active.
    {
        auto in = idle;
        in.vcnActiveSubmits = 1u;
        expect(evaluate_runpm_gate(in) == RunPmGateReason::VcnActive,
               "active VCN submission blocks runtime PM with VcnActive");
        expect(std::strcmp(runpm_gate_name(RunPmGateReason::VcnActive), "vcn-active") == 0,
               "VcnActive name matches telemetry");
    }

    // Compute (KCQ) in-flight.
    {
        auto in = idle;
        in.computeInFlight = 2u;
        expect(evaluate_runpm_gate(in) == RunPmGateReason::ComputeInFlight,
               "in-flight compute blocks runtime PM with ComputeInFlight");
        expect(std::strcmp(runpm_gate_name(RunPmGateReason::ComputeInFlight), "compute-in-flight") == 0,
               "ComputeInFlight name matches telemetry");
    }

    // S3 suspend/resume in progress inhibits runtime PM timer.
    {
        auto in = idle;
        in.s3InProgress = true;
        expect(evaluate_runpm_gate(in) == RunPmGateReason::S3InProgress,
               "S3 in progress inhibits runtime PM");
    }

    // Live user BAR0 mmap and Func 1 audio in D0.
    {
        auto in = idle;
        in.liveUserBar0MmapCount = 1u;
        expect(evaluate_runpm_gate(in) == RunPmGateReason::UserBar0Mapped,
               "live BAR0 mmap blocks runtime PM");
    }
    {
        auto in = idle;
        in.audioFuncInD3 = false;
        expect(evaluate_runpm_gate(in) == RunPmGateReason::AudioInD0,
               "Func 1 audio in D0 blocks runtime PM");
    }

    // Idle hysteresis behavior (5 s threshold).
    constexpr uint64_t k5s = 5000ull * 1000000ull;
    RunPmHysteresis h {};
    expect(!h.ready(1000ull * 1000000ull, true, k5s), "first idle tick arms hysteresis");
    expect(!h.ready(5999ull * 1000000ull, true, k5s), "1 ms before threshold still waits");
    expect(h.ready(6000ull * 1000000ull, true, k5s), "at threshold triggers entry");
    // Blocker resets hysteresis window.
    expect(!h.ready(6500ull * 1000000ull, false, k5s), "blocker resets hysteresis");
    expect_u64("idleSinceNs cleared on blocker", h.idleSinceNs, 0ull);
    expect(!h.ready(7000ull * 1000000ull, true, k5s), "re-armed after blocker");
    // Clock moving backwards resets safely without unsigned underflow.
    expect(!h.ready(5000ull * 1000000ull, true, k5s), "backwards clock resets safely");
    expect(h.ready(10000ull * 1000000ull, true, k5s), "reaches threshold after reset");
}

void test_kernel_hardening_contracts(const std::string &root) {
    const std::string srcDir = root + "/src/garnet/src";
    const std::string drv   = slurp(srcDir + "/GarnetDriverPmS3.cpp") + "\n" +
                              slurp(srcDir + "/GarnetDriverStages.cpp");
    const std::string life  = slurp(srcDir + "/amd/garnet_s3_lifecycle.cpp");
    const std::string pfb   = slurp(srcDir + "/GarnetPrimaryFbCore.cpp") + "\n" +
                              slurp(srcDir + "/GarnetPrimaryFbFams2Pm.cpp");
    const std::string accel = slurp(root + "/src/garnet-accel/src/garnet_accel_display_impl.inc");

    // S3 status telemetry, Mode 1 error check, S3->RunPM inhibit, WillNotSleep.
    expect(drv.find("\"Garnet,S3Status\"") != std::string::npos &&
           drv.find("\"Garnet,S3State\"") != std::string::npos,
           "Garnet,S3Status and Garnet,S3State publish wake/suspend telemetry");
    expect(drv.find("amdgpu::smu_mode1_reset(devCtx) != kIOReturnSuccess") != std::string::npos &&
           drv.find("s3Machine.quarantine(") != std::string::npos,
           "GarnetDriver fails closed to quarantine if aborted-S3 Mode 1 reset fails");
    expect(drv.find("runpm_set_s3_inhibit(runPm, true)") != std::string::npos &&
           drv.find("runpm_set_s3_inhibit(runPm, false)") != std::string::npos,
           "GarnetDriver inhibits runtime PM timer across S3 suspend/resume");
    expect(drv.find("kIOMessageSystemWillNotSleep") != std::string::npos &&
           drv.find("decide_will_not_sleep_action") != std::string::npos &&
           drv.find("FullS3Resume") != std::string::npos,
           "GarnetDriver handles kIOMessageSystemWillNotSleep including Suspended -> FullS3Resume unwind");
    expect(drv.find("dmubHandoffPrepareS3Resume()") != std::string::npos &&
           drv.find("s3ResetHwIrqCache(this)") != std::string::npos &&
           drv.find("ScopedGfxOffGuard resumeGfxGuard") != std::string::npos,
           "GarnetDriver S3 resume resets DCN IRQ cache, unlocks DMUB handoff, and guards restore under ScopedGfxOffGuard");
    expect(pfb.find("coldWakePrimaryLocked(") != std::string::npos &&
           pfb.find("decide_primary_s3_wake_action(") != std::string::npos,
           "GarnetPrimaryFramebuffer performs cold-DCN bringup on post-D3cold/BACO wake");

    // Runtime PM failed-enter barrier recovery & D3hot return check & VCN/compute snapshot.
    expect(life.find("n1c_pm_activity_snapshot") != std::string::npos &&
           life.find("in.vcnActiveSubmits") != std::string::npos &&
           life.find("in.computeInFlight") != std::string::npos,
           "garnet_s3_lifecycle checks VCN and compute activity separately");
    expect(life.find("if (!pci_set_d_state(ctl.pci, 3u))") != std::string::npos,
           "garnet_s3_lifecycle checks PCIe D3hot transition return status");
    expect(life.find("runpm_wake_locked(ctl, /*skipBacoExit=*/true)") != std::string::npos,
           "garnet_s3_lifecycle avoids stuck Draining barrier on failed SMU BACO enter");
    expect(life.find("audio_d3=%u") != std::string::npos,
           "Garnet,RunPmStatus reports Func 1 audio D3 state");

    // Multi-display DPMS UCLK unpin + VCN/escape-hatch/awake guards + default sleep safeguards.
    expect(pfb.find("autoSecondaryIsActive()") != std::string::npos &&
           pfb.find("autoSecondaryScanoutLit()") != std::string::npos &&
           pfb.find("dpms_may_unpin_uclk(fDpmsBlanked, secondaryLit,") != std::string::npos &&
           drv.find("autoSecondaryScanoutLit()") != std::string::npos &&
           pfb.find("amdgpu::vcn5::is_active(") != std::string::npos &&
           pfb.find("\"primaryfb-dpms-unpin\", true") != std::string::npos,
           "GarnetPrimaryFramebuffer and GarnetDriver guard DPMS UCLK unpin and RunPM via autoSecondaryScanoutLit while preserving autoSecondaryIsActive");
    expect(drv.find("kIOPMPreventSystemSleep") != std::string::npos &&
           accel.find("kIOPMPreventSystemSleep") != std::string::npos,
           "Default garnet-s3=0 system-sleep safeguards remain intact");
}

} // namespace

int main(int argc, char **argv) {
    test_s3_state_machine_and_quarantine();
    test_s3_ordered_teardown_and_resume();
    test_runtime_pm_interlocks_and_hysteresis();
    if (argc > 1) test_kernel_hardening_contracts(argv[1]);

    if (gFail != 0) {
        std::fprintf(stderr, "s3_baco_test: %d/%d FAILED\n", gFail, gRun);
        return 1;
    }
    std::printf("s3_baco_test: %d/%d PASS\n", gRun, gRun);
    return 0;
}
