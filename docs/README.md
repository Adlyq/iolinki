# iolinki Documentation

Documentation for the `iolinki` IO-Link Device Stack. The companion **master**
stack is [iolinki-master](https://github.com/w1ne/iolinki-master).

## Start here

- **[README](../README.md)** — project overview, installation and quick start
- **[API_INTEGRATION](API_INTEGRATION.md)** — API reference (signatures, error
  codes) and integration workflow: lifetimes, ISR/PHY wiring, limitations
- **[SPEC_CONFORMANCE](SPEC_CONFORMANCE.md)** — spec clause → implementation →
  test overview; the per-case status and residual reasons live in
  [`tests/conformance_audit.csv`](../tests/conformance_audit.csv)

## Integration

- **[PORTING](PORTING.md)** — platform, bare-IDE and RTOS porting contract,
  including the memory budget (RAM, workspace, stack, ROM)
- **[STORAGE](STORAGE.md)** — application-owned persistence, the tag entries and Data Storage
- **[feature-trimming](feature-trimming.md)** — structural switches, runtime
  capability bits and capacity overrides

## Development

- **[CODE_FLOW](CODE_FLOW.md)** — main-loop/ISR call flow and ownership (中文)
- **[TESTING](TESTING.md)** — unit, differential and matrix gates
- **[MAINTENANCE](MAINTENANCE.md)** — workflow and commit types, conventions,
  branch model, releases and upstream adoption

## Security

- **[security/THREAT_MODEL](security/THREAT_MODEL.md)** — STRIDE analysis aligned to
  the IO-Link Security Design and Development Guideline
- **[security/CRA](security/CRA.md)** — EU Cyber Resilience Act scope

## Reference implementations

- **[examples/stm32g0_tiol112](../examples/stm32g0_tiol112/README.md)** — STM32G0B1RE
  + TIOL112 bare-metal port, the reusable TIOL112 driver contract and the bench
  procedure (`tools/bench_run.py`)
- **[examples/reference_device](../examples/reference_device/README.md)** — minimal
  device on the host virtual PHY

## Specification (source of truth)

- **[IO-Link Interface Spec V1.1.5](IOL-Interface-Spec_10002_V1.1.5_Oct2025/)** —
  **authoritative**. When code, comments or docs disagree with this PDF, the PDF
  wins.
- The Test Spec PDF in the same directory is the reference for the conformance
  matrix; the machine-readable per-case status is
  [`tests/conformance_audit.csv`](../tests/conformance_audit.csv).
