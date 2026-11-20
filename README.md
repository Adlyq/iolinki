# iolinki: Open-Source IO-Link Device Stack

**Hardware-Agnostic IO-Link Protocol Stack for Bare-Metal and Host Systems**

The companion master stack is [iolinki-master](https://github.com/w1ne/iolinki-master).

## Overview

`iolinki` is a professional-grade, open-source IO-Link Device Stack (implements IO-Link V1.1.5, Package 2025 — the latest published specification package) designed with complete hardware independence and comprehensive test coverage. Built from the ground up using test-driven development, every component is testable without hardware.

### Key Features

- **Hardware-Agnostic**: Runs on any platform via clean PHY abstraction
- **Test-Driven**: 100% mock-based unit testing from day one
- **Portable**: bare-metal and host (Linux) compatible
- **Virtual Testing**: Conformance verification against virtual IO-Link Master
- **Open Source**: Transparent, vendor-agnostic implementation

### Licensing

**Dual-licensed: GPLv3 or Commercial.** GPLv3 covers open-source use, including
production, as long as your work that includes `iolinki` is released under the
GPLv3. A commercial license is required only for closed-source products and is
one-time, royalty-free, per named product family.

- **Indie** — €1,399, for an independent developer or sole trader.
- **Company** — €4,699, held by a legal company for one family.
- **Enterprise** — custom scope and pricing.

Indie and Company include 12 months of updates and bug fixes. Scope, support
hours and assistance terms are defined in [LICENSE.COMMERCIAL](LICENSE.COMMERCIAL);
the signed agreement governs.

**Shipping a closed-source product?** A commercial license removes the GPLv3
obligations — email **andrii@shylenko.com** for terms. See [LICENSE](LICENSE)
and [LICENSE.COMMERCIAL](LICENSE.COMMERCIAL).

## Quick Start

For a runnable counter/button/LED software example, see
[examples/reference_device](examples/reference_device/README.md). For a
board-specific ISR two-pump PHY reference (STM32G0 + L6362A), see
[examples/stm32g0_l6362a_raw](examples/stm32g0_l6362a_raw/README.md), and the
[STM32G0B1RE + TIOL112 reference device](examples/stm32g0_tiol112/README.md) for a real
transceiver.
Physical board ports and commercial-master validation are separate from the host
simulation; see [PORTING](docs/PORTING.md) for the bare-IDE integration path.

### Installation

#### Ubuntu/Debian
```bash
sudo apt-get update
sudo apt-get install -y cmake build-essential libcmocka-dev clang-format cppcheck
```

#### macOS
```bash
brew install cmake cmocka clang-format cppcheck
```

### Building

```bash
cmake -B build
cmake --build build
```

### Running Examples

```bash
./build/examples/simple_device/simple_device
```

See [examples/](examples/) for the counter/button/LED reference device, the
STM32G0 ports and the conformance device.

### Running Tests

```bash
cmake -B build && cmake --build build
ctest --test-dir build --output-on-failure
./tools/gates.sh quick    # format, file size, shellcheck, ownership, nullability, docs refs, dead fields, public API, test conventions
```

The gate groups and the change-to-gate mapping are in
[TESTING](docs/TESTING.md).

### Development Tools (pre-commit)

To ensure code quality, `iolinki` uses `pre-commit` hooks. These hooks run `clang-format`, `cppcheck`, `ruff`, and `shellcheck` automatically before each commit.

1. **Install pre-commit**:
   ```bash
   pip install pre-commit
   ```

2. **Install the git hooks**:
   ```bash
   pre-commit install
   ```

3. **(Optional) Run on all files**:
   ```bash
   pre-commit run --all-files
   ```

## Test Environments

### Quality gates (local)

`tools/gates.sh` runs only the groups you name and stops at the first failure
(`--keep-going` runs the rest and summarises):

```bash
./tools/gates.sh quick        # seconds, no build
./tools/gates.sh quick build test gcc
./tools/gates.sh quick build test gcc static docs package --keep-going
./tools/gates.sh all          # every group
```

The groups are `quick`, `build`, `test`, `gcc`, `sanitize`, `memcheck`,
`analyzer`, `static`, `docs`, `matrix`, `perf`, `package` and `fuzz`; what each
one checks, and which gates a given change must run, is in
[TESTING](docs/TESTING.md).

### Docker (Primary & Recommended)
Docker is the primary and recommended environment for running all `iolinki` tests. This ensures a consistent environment with all tools (CMocka, Cppcheck, Doxygen, Clang-Format) pre-configured.

```bash
./run_all_tests_docker.sh
```

### Local (Requires Manual Dependencies)
To run tests locally, ensure you have `libcmocka-dev` installed:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

### Full Validation Suite (All Platforms + Conformance)
```bash
./test_all.sh
```

## IO-Link V1.1.5 Conformance

Conformance status is tracked case by case, not by a headline test count:

- **[Spec conformance matrix](docs/SPEC_CONFORMANCE.md)** — feature -> implementation -> test.
- **[Machine-readable audit](tests/conformance_audit.csv)** — authoritative per-case status.

Current disposition, counted from the `status` column of the audit CSV:

<!-- BEGIN GENERATED: conformance_counts_readme (tools/gen_docs.py) -->
**116 direct / 19 n/a / 7 out-of-scope** of 142 Test Spec case IDs.
The out-of-scope items are physical/HIL or product-IODD work; they are not claimed as library conformance.
<!-- END GENERATED -->

There are no in-scope `partial` or `gap` entries.

Run the host suite and the traceability gate with:

```bash
cmake -B build && cmake --build build
(cd build && ctest --output-on-failure)
```

### Building for Bare Metal

```bash
cmake -B build/bare -DIOLINK_PLATFORM=BAREMETAL -DBUILD_TESTING=OFF
cmake --build build/bare
./build/bare/examples/bare_metal_app/bare_metal_app
```

## Project Status

The stack implements the in-scope IO-Link V1.1.5 device behaviour: Process Data,
ISDU, Events, Data Storage and the ISR two-pump transport. Conformance is tracked
per Test Spec case, not by a headline test count:

- **[Spec conformance matrix](./docs/SPEC_CONFORMANCE.md)** — feature ->
  implementation -> test, plus residual risks.
- **[Machine-readable audit](./tests/conformance_audit.csv)** — per-case status.

## Documentation

- **[docs/](./docs/README.md)** — full documentation index
- **[API integration](./docs/API_INTEGRATION.md)** — public API (signatures, error
  codes) and integration workflow
- **[PORTING](./docs/PORTING.md)** — platform bring-up and the memory budget
- **[TESTING](./docs/TESTING.md)** and **[MAINTENANCE](./docs/MAINTENANCE.md)** — quality
  gates, conventions, branch model and upstream-adoption rules

## Security

- **[SECURITY.md](./SECURITY.md)** — coordinated disclosure policy and CRA-ready
  vulnerability handling
- **[Threat model](./docs/security/THREAT_MODEL.md)** — STRIDE analysis aligned to
  the IO-Link Security Design and Development Guideline (Order No. 10.512), every
  claim anchored to code and tests
- **[CRA overview](./docs/security/CRA.md)** — what the EU Cyber Resilience Act
  means for devices built on this stack; free vs. commercial deliverables
- **SBOMs** — CycloneDX 1.6 + SPDX 2.3 attached to every tagged release

## Related Projects

- **[iolinki-master](https://github.com/w1ne/iolinki-master)** — the companion
  standalone IO-Link **master** stack (multi-port controller). Split from this
  repository on purpose; it reuses only the narrow shared CRC/frame/PHY pieces
  and is CI-validated against this device stack over a simulated wire.

## Releases

Releases for this branch are published from `origin`
([Adlyq/iolinki](https://github.com/Adlyq/iolinki/releases)). Upstream releases
at `w1ne/iolinki` are a separate line and are not the source of this branch.

Each release includes:
- **Test Results**: Complete test suite validation
- **Build Artifacts**: Pre-compiled examples and test binaries
- **Documentation**: Updated docs and guides

To create a new release (see [docs/MAINTENANCE.md](docs/MAINTENANCE.md)):
```bash
git switch own_dev
git tag -a vX.Y.Z -m "Release version X.Y.Z"
git push origin vX.Y.Z
```

## Development Philosophy

**Test-Driven from Ground Zero**: All development is built on mocks and abstractions. Every component is testable without hardware. Conformance verification runs against a virtual IO-Link Master on each release.

## License

This project is dual-licensed under the **GPLv3** (free, for open-source/GPLv3 use)
and a **commercial license** (for closed-source / proprietary products that cannot
accept the GPLv3 copyleft). Shipping a proprietary product? Email
**andrii@shylenko.com**. See [LICENSE](LICENSE) and [LICENSE.COMMERCIAL](LICENSE.COMMERCIAL).

## Contributing

Contributions are welcome! See
[docs/MAINTENANCE.md](./docs/MAINTENANCE.md#3-development-workflow) for the
workflow and commit conventions, and
[open issues](https://github.com/Adlyq/iolinki/issues) for work in progress.
