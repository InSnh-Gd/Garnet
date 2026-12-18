# HDCP 1.4 / 2.3 PSP Trusted Application and DCN 4.01 Architecture

> **Verification Status**:
> - **Offline verification**: Linux host ASan+UBSan unit tests (`psp_ta_test`, `dcn41_hdcp_test`, `dcn41_hdcp_hw_test`, `fw_loader_test`, plus full `src/garnet/tests` and Meson test suites), real RDNA 4 TA container binary parsing (`psp_14_0_2_ta.bin` and `psp_14_0_3_ta.bin`), and unsigned MacKernelSDK `Garnet.kext` cross-builds (`GARNET_BOOTKC_LATEBIND=0` and `1`, `check-embed-dual` verifying both `fw_psp_14_0_2_ta` and `fw_psp_14_0_3_ta`, zero FP/SSE, zero red-zone, zero unresolved KPI imports) pass.
> - **Live RDNA 4 hardware verification**: **Partial / `UNTESTED / RELEASE-BLOCKING`**. Navi 44 (PSP `14.0.2`) boot-time `TaFwType::Asd` extraction + `PSPGfxCmd::LOAD_ASD` and 0-based `session_id == 0` acceptance are live-verified on RX 9060 XT (`2026-12-18`: `Garnet,PspAsdLoaded = Yes`, `Garnet,PspAsdSessionId = 0`, `Garnet,PspTaPresent = Yes`, `Garnet,PspTaDtmPresent = Yes`, `Garnet,PspTaHdcpPresent = Yes`). Live bare-metal DTM/HDCP `LOAD_TA` / `INVOKE_CMD` / `UNLOAD_TA` round-trips, DisplayPort AUX and HDMI I2C port `0x74` encryption handshakes against physical HDCP 1.4/2.3 monitors/repeaters, Navi 48 (PSP `14.0.3`), and S3 sleep/wake TA teardown remain **`UNTESTED / RELEASE-BLOCKING`**.

## 1. Security Boundary: Link-Layer HDCP vs macOS FairPlay CDM

Garnet's HDCP subsystem implements **link-layer content protection** between the GPU's DCN 4.01 display transmitters and an external DisplayPort or HDMI sink, backed by AMD's signed Platform Security Processor (PSP) Trusted Applications (`TA_FW_TYPE_PSP_HDCP` and `TA_FW_TYPE_PSP_DTM`).

Link-layer HDCP is distinct from macOS FairPlay Streaming and CoreMedia Content Decryption Modules (CDM):

| Capability | Owner | Garnet Status |
| --- | --- | --- |
| Physical DisplayPort / HDMI link encryption (HDCP 1.4 & 2.2/2.3) | AMD PSP HDCP/DTM TAs + DCN 4.01 DIO/HPO encryption control + `dcn41_hdcp_hw.{hpp,cpp}` | Live hardware wiring complete; bare-metal verification **`UNTESTED / RELEASE-BLOCKING`** |
| macOS FairPlay / CoreMedia CDM (Safari 4K HDR, Apple TV+, DRM decryption keys) | Apple-signed FairPlay CDM, system entitlements, and protected media attestation | **Not provided** (`HdcpCapabilityReport::fairplay_cdm_capable` always reports `false`; `Garnet,HdcpState` explicitly publishes `fairplay=0`) |

Garnet enforces a strict fail-closed contract: the driver never reports HDCP as authenticated or encrypted unless `TaFwType::Asd` and both signed AMD TAs (`HDCP` and `DTM`) load with valid PSP session IDs (0-based `session_id != 0xFFFFFFFF`) and the sink cryptographic handshake completes without error.

## 2. Firmware Prerequisites (Multi-SKU Navi 44 & Navi 48)

Both RDNA 4 families ship a `ta_firmware_header_v2_0` container registered under `FwId::PSP_TA` in `src/garnet/src/amd/fw_table.cpp`:

| Silicon | PSP IP Version | Container Blob | Included TA Sub-Binaries |
| --- | --- | --- | --- |
| Navi 44 (`gfx1200`) | `14.0.2` | `psp_14_0_2_ta.bin` | `ASD` (`1`), `HDCP` (`4`), `DTM` (`5`) |
| Navi 48 (`gfx1201`) | `14.0.3` | `psp_14_0_3_ta.bin` | `ASD` (`1`), `HDCP` (`4`), `DTM` (`5`), `RAS` (`3`) |

Before any TA binary is staged into VRAM or submitted to the PSP GPCOM ring, `amdgpu::psp_ta::extract_ta_binary()` and `parse_ta_container()` (`src/garnet/src/amd/psp_ta_pure.h`) validate the container zero-copy and fail closed on any anomaly:

- Exact container length (`common_firmware_header.size_bytes == blob_size`), `header_version_major == 2`, `header_version_minor <= 1`, and non-overlapping header/descriptor bounds.
- Non-empty TOC with zero duplicate `fw_type` entries and every `(offset_bytes, size_bytes)` strictly within `ucode_size_bytes`.
- AMD PSP `$PS1` signed image framing on every sub-binary: magic `"$PS1"` at `+0x10`, non-zero `is_signed` flag at `+0x30`, minimum length `>= 516` bytes (`256 B` header + body + `>= 256 B` RSA signature), and `size_signed <= sub_size - 512`.

In BootKC mode (`GARNET_EMBED_FW=0`), `psp_14_0_*_ta.bin` is additionally verified against its compile-time SHA-256 manifest before reaching `FwId::PSP_TA`. Missing, truncated, corrupt, or unsigned blobs fail closed before any PSP ring transaction is issued.

## 3. PSP 14.0.x TA Ring Lifecycle and S3 Teardown

`src/garnet/src/amd/psp_ta_pure.h` defines the packed 1024-byte `PspGfxCmdResp` ABI (`cmd` at `+28`, `resp.status` at `+864`, `resp.session_id` at `+868`) and pure builders for:

- `GFX_CMD_ID_LOAD_TA` (`0x1`): validates 4 KiB alignment and bounds for both the staged TA binary (`fwPriBusAddr`) and the per-TA shared memory buffer (`>= 16 KiB` for `HDCP` and `DTM`).
- `GFX_CMD_ID_INVOKE_CMD` (`0x3`): validates active `session_id` (`!= kInvalidTaSessionId` `0xFFFFFFFF`), non-zero `ta_cmd_id`, and up to 4 optional `PspGfxBufDesc` descriptors without 64-bit address wrap.
- `GFX_CMD_ID_UNLOAD_TA` (`0x2`): validates active `session_id` and terminates the PSP TA session.

`src/garnet/src/amd/psp_v14_0.cpp` wires `psp_asd_initialize`, `psp_ta_load`, `psp_ta_invoke`, `psp_ta_unload`, and `psp_ta_unload_all` onto the existing PSP GPCOM ring (`psp_ring_cmd_submit`) without altering existing SOS, TOC/TMR, or RLC autoload bring-up paths:

1. **Coherency**: `psp_ta_load` zeros and stages the validated sub-binary into `fwPriVramOff` followed by `amdgpu_hdp_flush(dev)`; `psp_ta_invoke` flanks ring submission with `amdgpu_hdp_flush(dev)` before submit and `amdgpu_hdp_invalidate(dev)` after success so CPU and PSP share consistent command buffers.
2. **No session leaks**: `TaSessionTable` refuses double-loading an already-active TA (`kIOReturnBusy`), accepts valid 0-based `session_id == 0` while rejecting `kInvalidTaSessionId` (`0xFFFFFFFF`) even if `resp.status == 0`, clears session ownership unconditionally on unload, and bumps a per-slot generation counter on every load/unload/reset.
3. **S3 and reset teardown**: `psp_ring_destroy()` checks `psp.taSessions.has_active_sessions()`. When no TAs are loaded, existing S3/reset teardown behavior is untouched. When TAs are active, `psp_ta_unload_all()` automatically unloads **HDCP before DTM** (because HDCP sessions reference DTM display topology), then any remaining TAs, strictly before `PSPCtrlCmd::DESTROY_RINGS`, and invalidates all TA slots afterward.

## 4. DCN 4.01 HDCP 1.4 / 2.3 Protocol State Machine

`src/garnet/src/dcn/dcn41_hdcp_pure.h` implements a freestanding, clock-injected, non-blocking protocol state machine parameterized by live `DisplayBinding` (`otg`, `dig`, `link`, `hpd`, `aux_or_ddc` across all 4 DCN 4.01 pipes).

```mermaid
stateDiagram-v2
    [*] --> Disabled
    Disabled --> CapProbe: start_auth (policy ON & PSP TA ready)
    CapProbe --> Auth23: Sink supports HDCP 2.2/2.3
    CapProbe --> FallbackAuth14: Type 0 & sink supports HDCP 1.4
    CapProbe --> FailedClosed: TA unavailable / unsupported / Type 1 on 1.4 sink
    Auth23 --> LocalityCheck: AKE_Init + Cert + km + H' (+ Pairing)
    Auth23 --> Reauth: Timeout (Cert / H' / Pairing) or REAUTH_REQ
    Auth23 --> FailedClosed: Bad cert / H' mismatch / TA loss
    LocalityCheck --> RepeaterTopology: SKE_Send_Eks on repeater
    LocalityCheck --> Authenticated: SKE_Send_Eks + 200 ms settle on sink
    LocalityCheck --> Reauth: L' timeout (>7 ms DP / >20 ms HDMI) after LC retries
    RepeaterTopology --> Authenticated: RxInfo + seq_num_V + V' + V + StreamManage + M'
    RepeaterTopology --> FailedClosed: MAX_DEVS / MAX_CASCADE / Type 1 violation / rollover / >3 s timeout
    FallbackAuth14 --> RepeaterTopology: Bksv + An/Aksv + 100 ms + R0' on repeater
    FallbackAuth14 --> Authenticated: R0' verified on direct sink
    FallbackAuth14 --> FailedClosed: Invalid KSV / R0' mismatch / Type 1
    Authenticated --> LinkIntegrityPoll: 2 s poll or CP_IRQ
    LinkIntegrityPoll --> Authenticated: Link intact
    LinkIntegrityPoll --> RepeaterTopology: Dynamic repeater READY
    LinkIntegrityPoll --> Reauth: CP_IRQ link fail / Ri' mismatch / REAUTH_REQ
    Reauth --> CapProbe: Retries remaining (encryption OFF)
    Reauth --> FailedClosed: Reauth budget exhausted
    Authenticated --> Disabled: HPD unplug / Modeset / S3 suspend / kill-switch
```

### Transport Coverage

- **DisplayPort AUX DPCD**:
  - HDCP 1.4 (`0x68000`–`0x6803B`): `Bksv`, `R0'`, `Aksv`, `An`, `V'.H0..H4`, `Bcaps`, `Bstatus`, `Binfo`, `KSV FIFO` (15-byte / 3-KSV bursts), and `Ainfo`.
  - HDCP 2.2/2.3 (`0x69000`–`0x6951F`): `rtx`, `TxCaps`, `cert_rx` (522 B), `rrx`, `RxCaps`, `E_kpub(km)` (128 B), `E_kh(km)`, `m`, `H'`, `rn`, `L'`, `E_dkey(ks)`, `riv`, `RxInfo`, `seq_num_V`, `V'`, `ReceiverIDList` (up to `31 x 5 = 155 B`), `V`, `seq_num_M`, `k`, `StreamID_Type`, `M'`, `RxStatus`, and `Type`.
  - Every DP AUX read/write is automatically split into `<= 16`-byte native AUX transactions (`dpcd_read_chunked` / `dpcd_write_chunked`).
- **HDMI I2C DDC Port `0x74`** (7-bit address `0x3A`):
  - HDCP 1.4 (`0x00` `Bksv`, `0x08` `Ri'`, `0x10` `Aksv`, `0x15` `Ainfo`, `0x18` `An`, `0x20` `V'`, `0x40` `Bcaps`, `0x41` `Bstatus`, `0x43` `KSV FIFO`).
  - HDCP 2.2/2.3 (`0x50` `HDCP2Version`, `0x60` `Write_Message`, `0x70` `RxStatus`, `0x80` `Read_Message` with strict `msg_id` and message-length framing checks).

### Protocol Safety Invariants

- **Timeouts**: `100 ms` `cert_rx`, `100 ms` `H'`, `7 ms` DP / `20 ms` HDMI `L'`, `200 ms` `E_kh(km)` pairing, `3000 ms` HDCP 2.2/2.3 repeater topology, `100 ms` `M'` stream ready, `200 ms` post-`SKE_Send_Eks` encryption settle, `100 ms` HDCP 1.4 `R0'` compute wait, `5000 ms` HDCP 1.4 repeater `READY` wait, and `2000 ms` link integrity poll interval.
- **Repeater limits**: HDCP 2.2/2.3 rejects `MAX_DEVS_EXCEEDED` (`> 31`), `MAX_CASCADE_EXCEEDED` (`> 4`), non-zero initial `seq_num_V`, and repeated/rolled-over `seq_num_V`; HDCP 1.4 rejects `MAX_DEVS_EXCEEDED` (`> 127`), `MAX_CASCADE_EXCEEDED` (`> 7`), and any KSV whose 40-bit Hamming weight is not exactly `20`.
- **Type 1 enforcement**: `ContentType::Type1` forbids HDCP 1.4 fallback and fails closed if any repeater advertises `HDCP1_DEVICE_DOWNSTREAM` or `HDCP2_0_REPEATER_DOWNSTREAM`.
- **Immediate teardown**: `on_hpd_unplug()`, `on_modeset_begin()`, and `on_s3_suspend()` disable encryption immediately, destroy the active PSP HDCP session handle, clear DTM topology, zero all session buffers (`cert_rx`, `bksv`, `downstream_ids`, `hdmi_msg_buf`), and transition to `Disabled`.

## 5. Live Hardware Controller and `IOFramebuffer` Integration

`src/garnet/src/dcn/dcn41_hdcp_hw_pure.h` and `src/garnet/src/dcn/dcn41_hdcp_hw.{hpp,cpp}` wire the freestanding `rdna4hdcp` state machine to live DCN 4.01 and PSP hardware across up to 4 display heads (`0` = primary, `1..3` = secondary) without pulling any SysKC (`IOFramebuffer`/`IODisplay`) symbols into `GARNET_BOOTKC_LATEBIND=1` BootKC builds:

- **Firmware loading & packaging**: `fw_loader_prepare()` (`src/garnet/src/amd/fw_loader.cpp`) validates `FwId::PSP_TA` (`psp_14_0_2_ta.bin` on Navi 44, `psp_14_0_3_ta.bin` on Navi 48) via `psp_ta::extract_ta_binary()` for both `HDCP` and `DTM` and populates `psp.ta_fw_blob` / `psp.ta_fw_blob_size` (leaving them null fail-closed if absent or corrupt without blocking core GPU boot). `src/garnet/Makefile`'s `check-embed-dual` target verifies both `fw_psp_14_0_2_ta_size` and `fw_psp_14_0_3_ta_size` are non-zero in dual-chip embedded builds.
- **Transport wiring (`src/garnet/src/dcn/dcn41_i2c_aux_xfer.{hpp,cpp}`)**:
  - `hdcp_dpcd_read()` / `hdcp_dpcd_write()` transfer native DPCD `0x68000`–`0x6803B` and `0x69000`–`0x6951F` in `<= 16 B` chunks through `ddc_execute_xfer()` (`kTxnDpNative`), serialized by `gDcnAuxLock[auxInst]` and yielding immediately on modeset, DPMS blank, or shutdown.
  - `hdcp_i2c_read()` / `hdcp_i2c_write()` serialize DDC port `0x74` (7-bit `0x3A`) transfers under `gDcnI2cLock` alongside EDID, SCDC, and DDC/CI, splitting multi-hundred-byte HDMI FIFO reads (534 B `AKE_Send_Cert` at `0x80`, up to 635 B KSV FIFO at `0x43`) into `<= 240 B` `DC_I2C` bursts while keeping `129 B` `AKE_No_Stored_km` writes (`0x60`) atomic in a single burst.
- **PSP TA bridge & DIO/HPO encryption control**:
  - Allocates two 4 KiB-aligned 16 KiB VRAM shared-memory buffers (`ta_dtm_shared_memory` and `ta_hdcp_shared_memory`) via `n1c_vram_alloc_excl`, flanked by `amdgpu_hdp_flush()` / `amdgpu_hdp_invalidate()`.
  - Loads `TA_FW_TYPE_PSP_DTM` first, then `TA_FW_TYPE_PSP_HDCP`, then invokes `TA_HDCP_COMMAND__INITIALIZE` (unloading cleanly on any partial failure).
  - Programs DIO/HPO link encryption strictly via PSP TA (`TA_DTM_COMMAND__TOPOLOGY_UPDATE_V3` with automatic `V2` fallback, `HDCP1_ENABLE_ENCRYPTION` / `HDCP2_SET_ENCRYPTION`, plus `HDCP1_ENABLE_DP_STREAM_ENCRYPTION` / `HDCP2_ENABLE_DP_STREAM_ENCRYPTION` on DisplayPort), then verifies live hardware protection via `GET_ENCRYPTION_STATUS` (`protection_level != 0`) before reporting authenticated.
- **macOS `IOFramebuffer` attributes, telemetry, and lifecycle hooks**:
  - Primary `AMDGarnetPrimaryFramebuffer` (`GarnetPrimaryFbCore.cpp`) and secondary `GarnetDisplayNub` (`GarnetDisplayNub.cpp`, forwarded by `garnetaccel::fb_attr_forwards_to_nub()` in `garnetaccel_pure.h`) handle `'hdcp'` (`kIOFBLimitHDCPAttribute`) and `'sHDC'` (`kIOFBLimitHDCPStateAttribute`) outside `fFbLock` / `gNubLock`, failing closed whenever `garnet-hdcp=0`, TA firmware is unavailable, or the display is disconnected/blanked/sleeping.
  - Honest read-only IORegistry telemetry is published under `Garnet,HdcpState` on display nodes (always carrying `fairplay=0`) plus `Garnet,HdcpPolicy` and `Garnet,PspTa*` on `GarnetDriver`.
  - HPD unplug, DP short-pulse `CP_IRQ` (DPCD `0x00201` bit 2), modeset begin, DPMS blank, S3 suspend (`HdcpDestroyAllSessions` + `HDCP -> DTM` TA unload strictly before `bringup_hw_suspend()` / `psp_ring_destroy()`), and S5 shutdown all tear down active sessions and zero-scrub both host scratch buffers and VRAM shared memory immediately.

## 6. Policy and Kill-Switch (`garnet-hdcp=0`)

Following Garnet's default-ON policy with explicit triage kill-switches:

- Absent boot-arg or `garnet-hdcp=1`: HDCP TA loading and protocol authentication are permitted when signed firmware is present.
- `garnet-hdcp=0`: Parsed in `GarnetDriverStages.cpp` (and re-applied on S3 resume in `GarnetDriverPmS3.cpp`) into both `psp_ta_set_hdcp_policy()` and `sharedDisplayHdcpController().setBootPolicy()`, blocking `TA_FW_TYPE_PSP_HDCP` / `TA_FW_TYPE_PSP_DTM` loading (`kIOReturnNotPermitted`), `'hdcp'`/`'sHDC'` activation, and DCN HDCP state-machine transitions with zero PSP ring, DP AUX, or HDMI I2C traffic.

## 7. Live Hardware Sign-Off Gates (`UNTESTED / RELEASE-BLOCKING`)

Before enabling live HDCP encryption in a release build, bare-metal verification on both Navi 44 and Navi 48 must confirm all of the following:

1. **PSP TA ring bring-up**: `psp_ta_load(DTM)` and `psp_ta_load(HDCP)` return `kIOReturnSuccess` with non-zero PSP session IDs on both Navi 44 (`PSP 14.0.2`) and Navi 48 (`PSP 14.0.3`), in both AuxKC (`GARNET_EMBED_FW=1`) and BootKC (`GARNET_EMBED_FW=0`) modes.
2. **DisplayPort HDCP 2.3 and 1.4**: Full authentication to `Authenticated` against a native HDCP 2.3 DP monitor and an HDCP 1.4-only DP sink with stable scanout (zero display blanking, zero `CP_IRQ` storm, zero AUX arbitration conflict with DDC/CI or link training).
3. **HDMI port `0x74` HDCP 2.3 and 1.4**: Full authentication over DC_I2C without interfering with SCDC `0x54` or DDC/CI `0x37` transactions, and steady `Ri'` polling over a 10-minute soak.
4. **Repeater and negative paths**: Verified handshake through an HDCP 2.3 repeater/dock, clean rejection on Type 1 over an HDCP 1.4 downstream device, and zero encrypted-state leakage on unplug or modeset.
5. **S3 sleep/wake and `garnet-hdcp=0`**: Clean `HDCP -> DTM -> DESTROY_RINGS` unload on S3 `WillSleep`, clean reload on wake with zero PSP timeouts or leaked session IDs, and zero TA loads or AUX/I2C HDCP traffic when booted with `garnet-hdcp=0`.
