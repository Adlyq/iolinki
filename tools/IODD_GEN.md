# IODD command-line tools

Generate an IODD 1.1 XML description from the device JSON (identity, process
data, physical layer, test configuration) and the C object dictionary (parameters),
inspect its process-data and parameter map, validate it, and create a reproducible
ZIP with a SHA-256 manifest.
Python 3.9+ and Node.js 12.22+ are required; a maintained Node.js release is
recommended. There are no pip/npm dependencies. Tests also require a C compiler;
`--od` additionally requires a Clang-compatible driver.

```sh
# identity/process data/physical layer only: no C table, no compiler needed
python3 tools/iodd_cli.py generate examples/reference_device/device.json

# the C table is read through an explicit compiler configuration
python3 tools/iodd_cli.py generate examples/switching_sensor/device.json \
  --od examples/switching_sensor/switching_sensor_od.c \
  --cc clang --target arm-none-eabi \
  --cflag=-Iinclude --cflag=-Iexamples/switching_sensor

python3 tools/iodd_cli.py inspect examples/switching_sensor/device.xml
python3 tools/iodd_cli.py validate examples/switching_sensor/device.xml
python3 tools/iodd_cli.py generate examples/switching_sensor/device.json \
  --od examples/switching_sensor/switching_sensor_od.c \
  --cc clang --target arm-none-eabi \
  --cflag=-Iinclude --cflag=-Iexamples/switching_sensor \
  -o /tmp/iolinki-SwitchingSensor-20261002-IODD1.1.xml
python3 tools/iodd_cli.py pack /tmp/iolinki-SwitchingSensor-20261002-IODD1.1.xml \
  -o /tmp/switching-sensor-iodd.zip
python3 tools/test_iodd_cli.py
```

`generate -o` overrides the JSON `output` path. Use the IODD filename
convention `Vendor-Device-YYYYMMDD-IODD1.1.xml` when exporting for engineering tools.
Generation is deterministic: dates come from JSON or the fixed release default,
not the wall clock. The shipped `device.xml` files are reproducible from the JSON
metadata plus the listed `--od` sources. Parameters exist only in the C table: the
JSON `variables` key is rejected (parameters live in the C table), and a device
without an OD source produces an IODD with no device-specific variables.

## Export compilation configuration

`--od` is read through the compiler, so `generate` needs an explicit configuration
for every source:

- `--cc <path>` — Clang-compatible driver used for the AST and the constant probes;
- `--target <triple>` — target triple for the export (for example `arm-none-eabi`);
  the host ABI is never assumed for the target;
- `--cflag=<flag>` — one compiler flag, repeatable, for example `--cflag=-Iinclude`
  or `--cflag=-DAPP_FEATURE=1`. Write the value as a single token after `=`, because
  a bare `-I...` would be parsed as another option.

All three are required as soon as `--od` is present; `--cc`/`--target`/`--cflag`
without `--od` is rejected, and a JSON-only run never invokes a compiler. There is no
implicit configuration source: `compile_commands.json` is not read or guessed, and
several translation units or ambiguous settings must be resolved by the caller
before invoking the tool. A missing compiler, a failing `-I`/`-D`, or a field the
compiler cannot fold into a constant is reported as an error, never replaced by a
default value.

The source is preprocessed once with the caller's flags, and the AST and the field
probes both read that same preprocessed translation unit. `-O` and any
`__OPTIMIZE__`-style conditional therefore follow the caller's configuration in
both channels; the probes are optimized only afterwards, which cannot change a
preprocessing decision.

## Included descriptions

- `examples/reference_device/device.json` and `.xml`: counter/button/LED application;
  input 24 bits (counter unsigned 16 bits at offset 8; button byte at offset 0),
  output one byte (LED bit 0). Product ID `reference-device`.
- `examples/switching_sensor/device.json` and `.xml`: unsigned measurement in 0.01
  units at offset 8, valid bit 1, switching-output bit 0. Index 256: threshold
  U16 RW, default 5000; 257: hysteresis U16 RW, default 200; 258: inversion U8
  RW, range 0..1, default 0; 259: teach U8 WO, write 1. Subindex 0; threshold
  must be at least hysteresis. Parameters are volatile. Product ID
  `switching-sensor`.

Process bit offset 0 is the least significant bit of the last byte of the
big-endian process-data record. For example `12 34 03` decodes as measurement
4660, valid true, switching output true. Both application examples use
illustrative vendor ID 1234; device IDs 5678/5679. Replace these with identifiers
assigned to your product before distribution. The reference connection is M12
four-pin: L+, NC, L-, C/Q; set the JSON communication fields for your actual board.

## JSON input

```json
{
  "vendorId": 1234,
  "deviceId": 5679,
  "vendorName": "MyCompany",
  "productName": "Switching sensor",
  "productId": "switching-sensor",
  "releaseDate": "2026-10-02",
  "version": "V1.0",
  "output": "device.xml",
  "physical": {
    "bitrate": "COM2", "minCycleTime": 1000,
    "sioSupported": false, "mSequenceCapability": 11
  },
  "processData": [{
    "id": "PD_Example",
    "in": { "id": "PD_IN", "bitLength": 24, "fields": [
      {"name": "Measurement", "bitOffset": 8, "bitLength": 16},
      {"name": "Valid", "bitOffset": 1, "bitLength": 1}
    ]}
  }]
}
```

## What the C table describes

The five application constructors in `include/iolinki/od.h` carry every parameter
attribute that reaches the IODD:

| Constructor | Datatype in the IODD | Source of the type |
| --- | --- | --- |
| `IOLINK_OD_STORAGE_SCALAR` | `UIntegerT`, 8/16/32 bits | `sizeof(*ptr)` (only 1/2/4 bytes) |
| `IOLINK_OD_STORAGE_BOOL` | `BooleanT`, 1 bit | explicit constructor |
| `IOLINK_OD_STORAGE_BYTES` | `OctetStringT`, `block_len` bytes | `block_len` (not the capacity) |
| `IOLINK_OD_HANDLER_SCALAR` | the declared datatype | explicit `datatype` argument |
| `IOLINK_OD_HANDLER_BYTES` | `OctetStringT`, `block_len` bytes | `block_len` |

Access rights are derived the same way the library derives them:

- STORAGE entries declare the full direction mask in `access`, so `accessRights` is
  `ro`, `rw` or `wo` from that mask. Only the five complete masks
  `RO`/`WO`/`RW`/`WO_LOCKED`/`RW_LOCKED` are accepted; bits outside
  `READ`/`WRITE`/`LOCK_PARAM`, `LOCK_PARAM` without `WRITE`, and a mask with no
  direction are rejected with their own reason instead of being exported as `ro`.
- HANDLER entries pass only the Parameter lock policy (`0U` or
  `IOLINK_OD_ACCESS_LOCK_PARAM`). Any other value — including a direction or an
  unknown bit — is rejected rather than masked away. Read access comes from a
  non-NULL read callback; write access comes from a non-NULL write callback, or —
  for `IOLINK_OD_WRITE_TRIGGER` — from a non-NULL `on_change` action. A TRIGGER
  entry with a write callback is a contradiction and is rejected, as is a TRIGGER
  entry without an action, a TRIGGER entry that declares data storage, and a
  HANDLER entry with no direction at all.
- An entry with no write direction that still binds `validate`/`on_change` is
  rejected: those hooks could never run (the initialization self-check reports the
  same table as a read-only hook).
- The Parameter lock itself is not an IODD attribute; it stays a protocol property.

IODD `VariableT` describes an index-level object, so an entry with `subindex != 0` or
`max_subindex > 0` is rejected with that explanation; each element must be declared
under its own index. Entries must also be reachable application objects: `handler`
must be `IOLINK_OD_HANDLER_NONE`, Table B.8 reserved indexes (`0x0004`–`0x000B`,
`0x001C`–`0x001F`, `0x00FF`) and standard-object indexes below `0x0040` (other than
the application-owned tags `0x0018`–`0x001A`) are refused, and STORAGE entries must
supply a non-NULL value pointer (plus `str_len` for byte strings). These checks
cover the static description only: run-time state that is known just after
initialization, such as a byte string's current length, is not inspected here and
stays the initialization self-check's job.

Scalar bounds are checked against the declared codec as well: `low <= high` and
`high` within the U8/U16/U32/Boolean maximum.

The exported `defaultValue` is the entry's `scalar_default`: it must lie inside the
declared range unless the entry is TRIGGER (whose default value is not stored).
Byte strings have no default content and therefore no `defaultValue`.

Entry names come from the `name` field, not from scanning the entry's source text:
the compiler folds the field's characters, so a literal, `"xName" + 1`, a `const`
array (optionally with an offset), a macro alias or a constant conditional yields
the resulting string. The folded bytes are decoded as UTF-8, which is the IODD text
contract: invalid UTF-8 is an explicit error, and a compilation configuration that
selects a non-UTF-8 execution character set is rejected rather than reinterpreted.
A name whose contents are only known at run time cannot be
folded and is an explicit error, never a guess. Types and other fields work the
same way: fixed-width typedefs, objects declared in headers, struct member pointers
(`&state.counter`), macro aliases for indices and `#if`-selected entries are
resolved under the given `--cc`/`--target`/`--cflag` configuration. Callback
NULL-ness must be a constant expression the compiler can fold — `NULL`, `0`, a cast
such as `((iolink_od_change_fn) NULL)`, or a macro expanding to one of those. A
table the compiler cannot fold, a table without a constant initializer, duplicate
indices within one source or across the given `--od` sources, and entries whose
static description contradicts these rules are all errors: the tool never emits a
guessed datatype, range or direction.

Process data supports one unconditional input/output record, unsigned/signed
integer fields and one-bit booleans. Conditional layouts, events, translations,
custom connection types and complete IO-Link profiles require an extended IODD.
The generated features declare no block parameterization or data storage.

## Official schema validation

`validate` checks the supported semantic subset and CRC. For full XML Schema
validation, supply an externally obtained official `IODD1.1.xsd`; it requires
`xmllint` (`libxml2-utils`). The tool uses `--nonet` and local schema includes.

```sh
curl --fail --location \
  https://io-link.com/fileadmin/user_upload/Downloads/Package_2025/IO-Device-Description_Specification_10.012_V1.1.5_Oct2025.zip \
  -o /tmp/iodd-spec.zip
printf '%s  %s\n' \
  d4b3f53bfc777e45938cf7b7d14fe9b65aa4dccea6875745b3912e1cc59d4dd2 \
  /tmp/iodd-spec.zip | sha256sum --check
unzip /tmp/iodd-spec.zip -d /tmp/iodd-spec
export IODD_SCHEMA=/tmp/iodd-spec/IO-Device-Description_Specification_10.012_V1.1.5_Oct2025/Schemas/IODD1.1.xsd
python3 tools/iodd_cli.py validate examples/switching_sensor/device.xml --schema "$IODD_SCHEMA"
python3 tools/iodd_cli.py pack examples/switching_sensor/device.xml \
  --schema "$IODD_SCHEMA" -o /tmp/sensor.zip
python3 tools/test_iodd_cli.py
```

Expected schema SHA-256:
`53e0e491725b8c744026b1ec7e10b96d0132bae2a03edaccbd222be42e2882d5`.
The specification/schema package retains the IO-Link Community's terms and is
not redistributed in this repository.

## Validation evidence and checksum reuse

Tests exercise generation, shipped-XML drift, index/range/type errors, process
bit overlap, unresolved references, tampered CRCs, reproducible ZIP output and
resource-path traversal. Export tests cover the constructor matrix (U8/U16/U32,
BOOL, byte strings, RO/RW/WO and TRIGGER handlers), typedef/header/member-pointer/
macro-alias/`#if` inputs and the explicit failure reasons for entries the compiler
or the rules reject. `IODD_CC` and `IODD_TARGET` override the compiler and target
triple used by the export tests (defaults: `clang`, `arm-none-eabi`).
They compile the actual switching-sensor C application, drive it through
`iolink_device_od_read`/`_write` and decode its emitted bytes with IODD offsets;
they also check default parameter read lengths/values and teach/subindex behavior.
With `IODD_SCHEMA`, all three shipped descriptions are checked against the
official October 2025 schema.

CRC stamping reuses Calum Knott's MIT-licensed
[IODDForge_Checker](https://github.com/calumk/IODDForge_Checker), pinned to
`f0ad3cf9ba4ceb0d81f0d5cf5bb649b86e4fe99f`. Its unchanged `src/crc.js` is vendored
as `tools/vendor/ioddforge/crc.mjs` with license and provenance. The stamp names
our tool `iolinki-iodd-cli`, not the official IODD Checker. CRC/schema validation
is not official IODD Checker approval or IO-Link device conformance testing.
Run the applicable official checker and product conformance tests before shipping.

## Example business-rule validation

The counter and switching-sensor descriptions also pass the genuine IO-Link
IODD Checker 1.1.4, in addition to the official October 2025 IODD 1.1 schema.
This older Checker result is separate from current Checker validation, device
certification and physical master testing. Checker binaries are not redistributed.
An operator-owned Checker wrapper can enable positive and negative regression tests:

```sh
IODD_CHECKER=/path/to/iodd-checker IODD_SCHEMA=/path/to/IODD1.1.xsd python3 tools/test_iodd_cli.py
python3 tools/package_release_iodds.py /tmp/release-iodds 2.1.1
```

JSON `testConfig` explicitly declares Config1/Config2/Config3 index and comma-separated
hexadecimal `testValue` octets. Both applications use writable ApplicationSpecificTag
(index 24) for Config1 (one byte) and Config3 (13 bytes). The sensor Config2 writes
threshold index 256 with 5000 (`0x13,0x88`); the counter deliberately tests unsupported
index 256 and requires IndexNotAvailable (`0x8011`). Adapt these to actual device
support; they are not arbitrary test indices. 