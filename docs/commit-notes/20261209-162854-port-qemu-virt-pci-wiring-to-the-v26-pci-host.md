# dev-arm: Port QEMU_Virt PCI wiring to the v26 PCI host

- **Date:** 2026-12-09 16:28   ·   **Branch:** pr/5-v26-virt

## Goal
Make the QPoints (QEMU virt) checkpoints restore on gem5 v26.
`virt_run.py` failed at startup with "GenericArmPciHost has no attribute
'down_request_port'": v26 made PciUpstream a C++ interface (82d4c878aa,
18ec4c985d). 82d4c878aa moved the four Python port helpers
(`down_request_port`, `down_response_port`, `up_request_port`,
`up_response_port`) onto `PciHost`; 18ec4c985d replaced them with
`internal_connect`, `connect_upper_bus` and `connect_device` and deleted
`RealView._attach_pci_device`. The VExpress platforms were ported
upstream; QEMU_Virt was not.

## Summary of changes
QEMU_Virt now wires PCI as VExpress_GEM5_Base does:
`internal_connect()`, `connect_upper_bus()` and `connect_device()`. Its
own `pci_bus` goes: the bus is now the host's `internal_bus`. For the
PCI part, old checkpoints are fine: their `board.realview.pci_bus`
section holds only zeroed power state and is ignored, and the new
`pci_host.internal_bus` has no section, so it keeps its defaults. This
commit alone does not make a QPoints restore work: it then stops on the
conditional predictor power state, which needs the upgrader in the next
commit.

Validation: the author reported that, with the next commit's upgrade,
all 27 QPoints checkpoints restore on v26 and run a short O3 window.
This was not compared with a pre-v26 run.

## Files changed
- `src/dev/arm/RealView.py` — QEMU_Virt: v26 PCI host calls, no separate
  pci_bus.
