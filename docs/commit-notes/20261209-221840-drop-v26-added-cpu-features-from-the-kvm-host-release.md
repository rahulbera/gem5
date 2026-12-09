# configs: Drop v26-added CPU features from the kvm-host release

- **Date:** 2026-12-09 23:21   ·   **Branch:** pr/5-v26-virt

## Goal
Keep restore CPU features equal to capture CPU features (the rule in
`_pick_release`) after v26; document the exceptions.

## Summary of changes
`--release kvm-host` is `ArmDefaultRelease` minus a drop set. v26 added
eight extensions the set did not remove, now dropped: `FEAT_SME2`,
`FEAT_SME2p1`, `FEAT_SME_F64F64`, `FEAT_SME_I16I64`, `FEAT_SME_B16B16`,
`FEAT_SME_F16F16`, `FEAT_SVE_B16B16`, `FEAT_WFxT`. `ID_AA64PFR1_EL1`
goes from `0x2000020` (SME=2) to the captured `0x20`; the new
`ID_AA64ISAR2_EL1` goes from WFxT=1 to 0. The rest of the `virt_run.py`
diff is comment.

## Where the rule is not met
Scope: kvm-host restores of QPoints snapshots (QEMU/KVM captures on
Graviton3, Neoverse V1, validated with gem5 25.1.0.1). "Captured" is
the capture CPU's value (`switch.core` of `m5.cpt`, the atomic core that
receives the captured state, or `provenance.json`
`unmapped_nonzero_cpregs`); "gem5" is what the restored guest reads;
`x>y` is captured x, gem5 y. None of this is new in v26: a 25.1.0.1
restore has the same extensions and values (`ID_AA64ISAR2_EL1`: 0).

### Overwritten at restore by the configured value
`ID_AA64PFR0_EL1` is `unserialize(0)` in `misc.cc`: `isa.cc` replaces
the checkpoint value and warns. Captured `0x1101000021111112`, gem5
`0x1001000112222`. Safe: boot (below).
- EL1-EL3: 1>2 (AArch64 only vs AArch64+AArch32). SEL2: 0>1
  (`FEAT_SEL2` is in the release; the guest is Non-secure).
- GIC: 1>0 (set only if a GICv3 CPU interface exists at reset). RAS
  2>0, CSV2 and CSV3 1>0: not modelled.

### Template or hard-wired values
The checkpoints hold the reference generator's template, or gem5 hard-
wires the value (the captured alias keys in `m5.cpt` are unused). Values
are hex. Safe as "boot" below, except CTR_EL0, MIDR_EL1, MPIDR_EL1.

| Register | Captured | gem5 | Fields |
|---|---|---|---|
| CTR_EL0 | b444c004 | 8444c004 | DIC, IDC 1>0 |
| MIDR_EL1 | 411fd401 | 410fd070 | part d40>d07, r1p1>r0p0 |
| MPIDR_EL1 | 80000000 | c0000000 | U 0>1 |
| REVIDR_EL1 | 1 | 0 | all 1>0 |
| ID_PFR1 | 30010000 | 1011 | GIC, GenTimer 3,1>0; Virt, Sec, Prog 0>1 |
| ID_PFR2 | 11 | reads 0 | SSBS, CSV3 1>0 |
| ID_MMFR3 | 2122211 | 2102211 | PAN 2>0 |
| ID_MMFR4 | 21110 | 0 | HPDS 2, CnP 1, XNX 1, AC2 1 >0 |
| MVFR0_EL1 | 10110222 | 11110222 | FPShVec 0>1 |
| MVFR1_EL1 | 13211111 | 1111111 | SIMDHP 2>1, FPHP 3>1, SIMDFMAC 1>0 |
| CLIDR_EL1 | 1000004 | 0 | Ctype1 unified, LoC 1>0 |

- `ID_PFR1` (AArch32 processor features): GIC, GIC sysreg interface;
  GenTimer, generic timer; Virt, Sec(urity), Prog(Mod): AArch32 at EL1+.
- `ID_PFR2`: SSBS, speculative store bypass safe; CSV3, cache
  speculation variant 3. Not modelled: the guest reads 0.
- `ID_MMFR3`: PAN, privileged access never. `ID_MMFR4`: HPDS, permission
  disables; CnP, common-not-private translations; XNX, execute-never
  control; AC2, `ACTLR2`.
- `MVFR0_EL1`: FPShVec, FP short vectors. `MVFR1_EL1`: SIMDHP, FPHP,
  half-precision (1 conversion only); SIMDFMAC, fused multiply-add.
- `MPIDR_EL1`: the guest reads `VMPIDR_EL2` (`readMPIDR`; `EL2Enabled`
  since SCR.NS=1); U (bit 30): multiprocessor>uniprocessor. `CLIDR_EL1`:
  the capture is in the AArch32 `clidr` key; the guest reads the
  separate `clidr_el1` key, which holds 0 (no cache levels).

### Release vs capture (other ID registers are restored as captured)
- Crypto: SHA512, SHA3, SM3, SM4 (`ID_AA64ISAR0_EL1`) and RNDR are
  advertised but not in the release: v26 implements them
  (`crypto64.isa`, `faultRng`); Undefined if executed. Adding
  `FEAT_SHA512`, `FEAT_SHA3`, `FEAT_SM3`, `FEAT_SM4`, `FEAT_RNG` would
  close it but changes 25.1-validated behaviour.
- Not implemented in gem5: DC CVAP, DC CVADP (DPB=2), STLUR, STLURB,
  STLURH (LRCPC=2). Undefined if executed (`misc.cc` has no mapping;
  `aarch64.isa` decodes only the LDAPUR loads); no release change closes
  it. Linux exposes them (`HWCAP_DCPOP`, `HWCAP2_DCPODP`,
  `HWCAP_ILRCPC`).
- Physical-address width: `ID_AA64MMFR0_EL1` `0x101125` (PARange=5, 48
  bit) as captured, `TCR_EL1.IPS` = 5; gem5 models 40 bits
  (`phys_addr_range_64`, `table_walker.cc`). No effect: all guest PAs
  are below 2^40, no address-size fault (FSC 0x00-0x03) in the traces.
- HAFDBS (hardware access-flag and dirty-bit update): not modelled. In
  all three `switch.core`, `id_aa64mmfr1_el1` is `0x10212122`
  (HAFDBS=2) and `TCR_EL1` HA, HD (bits 39, 40) are set. gem5 faults
  whenever AF is 0 (`table_walker.cc`, `@todo`); the capture CPU takes
  none. The kernel resolves them in software: right results, extra
  work. jq-2598: 1,173 access-flag faults (FSC 0x0b: 676 prefetch, 479
  EL0 data, 18 EL1 data) and 316 write-permission faults (FSC 0x0f,
  WnR=1; some probably dirty-bit management); gin-2121 and gson-1093
  take no access-flag faults (gin-2121 takes one write-permission
  fault). Modelling HAFDBS is a deferred fidelity item.
- PMU: `ID_AA64DFR0_EL1` `0xf010305509` (PMUVer=5) and `ID_DFR0`
  `0x5011099` (PerfMon=5) advertise PMUv3p4, but `pmu=Null` (v26 and
  25.1): registers read 0, ignore writes, warn (`isa_device.cc`); no
  traced restore warns.
- Advertised, no release gate (inert at EL1, EL2/stage 2 only, or not
  gated), e.g. FHM, LRCPC loads (LDAPR, LDAPUR), BF16, DGH, LOR, CnP,
  IESB, BBM, DFR0 DebugVer=9, BRPs/WRPs;
  `MMFR1` VH, XNX, PAN=2, HPDS=2; `MMFR2` AT (LSE2), FWB.
- Released, not captured: SEL2, TTST, LVA, LPA, XS, FLAGM2, TLBIOS/
  TLBIRANGE, HCX, FGT; the guest booted without them.

## Why the differences are safe
- boot: the kernel read the register once during capture and keeps its
  sanitized copy in the restored memory (readers such as
  `__cpuinfo_store_cpu` run at boot); this single-vCPU guest never
  re-reads it. An EL0 read traps to EL1 (`FEAT_IDST`) and is emulated
  from that copy (`REVIDR_EL1` as 0); `CLIDR_EL1` is UNDEFINED at EL0
  on any CPU. AArch32 registers matter only to compat EL0 code.
- CTR: also read live; line sizes match. The boot copy says IDC=DIC=1,
  so the kernel skips `DC CVAU` and `IC IVAU` (gem5 keeps fetch
  coherent); userspace sees 0 and runs extra maintenance.
- MIDR: an EL0 read is emulated from the live register
  (`do_emulate_mrs`; jq-2598 userspace read MIDR_EL1 twice in the
  window, EC 0x18 traps); `/proc/cpuinfo` says Neoverse V1. Userspace
  only picks among tuned routines (glibc `init_cpu_features`): speed.
  Deferred, the captured MIDR_EL1 and MPIDR_EL1: a restore overwrites
  `MIDR`/`VPIDR` from the `midr`/`vpidr` keys, so rewrite those (and
  `vmpidr`) in `m5.cpt` copies.
  MPIDR: read at boot, hotplug, suspend only; EL0 reads are a constant.
- Crypto, RNDR, DC CVAP/CVADP, STLUR*: no `UndefinedInstruction` in
  each restore's `Faults` trace. HAFDBS is not an instruction: see its
  fault counts above.

## Validation
gin-2121, jq-2598 and gson-1093 (`cpt.0`, upgraded copies), restored
with `--release kvm-host --settle-insts 0 --warmup-insts 1000000
--detailed-insts 20000000`, before and after, exit 0. The `switch.core`
PFR1 warning is gone; the PFR0 and `start.core` warnings stay.
simTicks (7872969816, 7445472075, 6995642355), simInsts, region IPC
(0.847, 0.895, 0.953), every other non-host stat and the console are
identical. Not checked: windows beyond 21M instructions.

## Files changed
- `configs/garfield/arm/virt_run.py` — drop set gains the eight v26
  extensions; the `_pick_release` comment lists the exceptions.
