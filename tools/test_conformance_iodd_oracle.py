#!/usr/bin/env python3
"""Compare the conformance reference device against the synthetic test IODD.

The synthetic IODD/profile is a test oracle, not a product IODD. It proves that
the generic library can serve the profile's identity, PD lengths and Config1/2/3/4
parameter contract. The expectations are read from
``examples/conformance_device/device.xml`` so the IODD, not this runner, is the
source of truth for lengths, access rights, test configuration, process-data
widths and the physical layer.
"""
from __future__ import annotations

import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from conformance_device_master import DeviceLink  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
EXPECTED = ROOT / "examples" / "conformance_device" / "iodd_expected.json"
IODD = ROOT / "examples" / "conformance_device" / "device.xml"
PROFILES = ROOT / "examples" / "conformance_device" / "conformance_profiles.c"

NS = {"i": "http://www.io-link.com/IODD/2010/10"}

# The IODD carries the "full" fixture identity and its 3-byte/1-byte process
# data, while the oracle runner starts the TYPE_0 profile. Table A.10 gives
# TYPE_0 no process data, so the fixture deliberately reuses the full profile's
# PD lengths and identity (see examples/conformance_device/conformance_profiles.c).
# The checks below pin that reuse instead of leaving the deviation implicit.
RUNNER_PROFILE = "type0"
IODD_PROFILE = "full"


def payload(response: bytes) -> bytes:
    if not response:
        raise AssertionError("empty ISDU response")
    length = response[0] & 0x0F
    if length == 0:
        return b""
    if length == 1:
        return response[2:-1]
    return response[1:-1]


def encode_pd(octets: int) -> int:
    if octets == 0:
        return 0
    if octets <= 2:
        return octets * 8
    return 0x80 | (octets - 1)


def decode_cycle_time(octet: int) -> int:
    """Decode a DPP1 MinCycleTime octet into microseconds (Table B.3)."""
    base = octet >> 6
    multiplier = octet & 0x3F
    if base == 0:
        return multiplier * 100
    if base == 1:
        return 6400 + multiplier * 400
    if base == 2:
        return 32000 + multiplier * 1600
    return 0


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def _octets(node: ET.Element, label: str) -> int:
    """Return a datatype's fixed length in octets from the IODD declaration."""
    if node.get("fixedLength") is not None:
        return int(node.get("fixedLength"))
    bit_length = int(node.get("bitLength", "0"))
    require(bit_length > 0 and bit_length % 8 == 0,
            f"{label}: bitLength {bit_length} is not a positive octet multiple")
    return bit_length // 8


def _hex_bytes(text: str) -> bytes:
    return bytes(int(part, 16) for part in text.split(","))


def load_iodd() -> dict:
    """Read the device contract from the synthetic IODD itself."""
    root = ET.fromstring(IODD.read_bytes())

    variables = {}
    for node in root.findall("i:ProfileBody/i:DeviceFunction/i:VariableCollection/i:Variable", NS):
        datatype = node.find("i:Datatype", NS)
        label = node.get("id", "?")
        require(datatype is not None, f"{label}: IODD variable has no inline Datatype")
        spec = {
            "id": label,
            "index": int(node.get("index")),
            "access": node.get("accessRights"),
            "octets": _octets(datatype, label),
        }
        require(spec["index"] not in variables, f"{label}: duplicate IODD variable index")
        variables[spec["index"]] = spec

    test_config = {}
    for node in root.findall("i:CommNetworkProfile/i:Test/*", NS):
        name = node.tag.rsplit("}", 1)[-1]
        test_config[name] = {"index": int(node.get("index")),
                             "value": _hex_bytes(node.get("testValue"))}

    def pd_octets(tag: str) -> int:
        node = root.find(f".//i:{tag}", NS)
        require(node is not None, f"IODD has no {tag}")
        return _octets(node, tag)

    physical = root.find("i:CommNetworkProfile/i:TransportLayers/i:PhysicalLayer", NS)
    require(physical is not None, "IODD has no PhysicalLayer")
    network = root.find("i:CommNetworkProfile", NS)
    require(network is not None, "IODD has no CommNetworkProfile")
    revision = network.get("iolinkRevision", "")
    require(revision.startswith("V") and "." in revision, f"unexpected iolinkRevision {revision!r}")
    major, minor = (int(part) for part in revision[1:].split("."))

    device = root.find("i:ProfileBody/i:DeviceIdentity", NS)
    require(device is not None, "IODD has no DeviceIdentity")
    variant = root.find(".//i:DeviceVariant", NS)
    require(variant is not None, "IODD has no DeviceVariant")

    return {
        "vendorId": int(device.get("vendorId")),
        "deviceId": int(device.get("deviceId")),
        "productId": variant.get("productId"),
        "revisionByte": (major << 4) | minor,
        "physical": {
            "minCycleTime": int(physical.get("minCycleTime")),
            "mSequenceCapability": int(physical.get("mSequenceCapability"), 0),
        },
        "processData": {"in": pd_octets("ProcessDataIn"), "out": pd_octets("ProcessDataOut")},
        "testConfig": test_config,
        "variables": variables,
    }


def load_profile_fixture() -> dict:
    """Read each fixture profile's identity source and PD lengths from C."""
    profiles = {}
    for chunk in PROFILES.read_text().split('.name = "')[1:]:
        name, rest = chunk.split('"', 1)
        identity = re.search(r"\.identity = &(\w+)", rest)
        stack = re.search(r"\.stack = \{([^}]*)\}", rest)
        require(identity is not None and stack is not None,
                f"{name}: fixture profile has no identity or stack initialiser")
        pd_in = re.search(r"\.pd_in_len = (\d+)U", stack.group(1))
        pd_out = re.search(r"\.pd_out_len = (\d+)U", stack.group(1))
        require(pd_in is not None and pd_out is not None,
                f"{name}: fixture profile has no PD lengths")
        profiles[name] = {
            "identity": identity.group(1),
            "pdIn": int(pd_in.group(1)),
            "pdOut": int(pd_out.group(1)),
        }
    return profiles


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_conformance_iodd_oracle.py <binary>", file=sys.stderr)
        return 2
    expected = json.loads(EXPECTED.read_text())
    identity = expected["identity"]

    link = DeviceLink(Path(sys.argv[1]), profile=RUNNER_PROFILE)
    try:
        iodd = load_iodd()
        profiles = load_profile_fixture()

        # The IODD and its JSON companion must describe the same profile. The
        # runner is the TYPE_0 fixture: the IODD carries the "full" identity and
        # its 3-byte/1-byte PD, while its capability byte is TYPE_0 and Table
        # A.10 gives TYPE_0 no process data. The deviation (TYPE_0 carrying the
        # full profile's PD) comes from the fixture reusing the full entry's
        # identity and lengths; pin that reuse at its source (the .identity
        # pointer and .pd_*_len values in conformance_profiles.c) because a
        # Type-0 master cannot drive the 2_V profile to compare at runtime.
        require(expected["profile"] == IODD_PROFILE,
                f"iodd_expected profile {expected['profile']!r} != IODD profile {IODD_PROFILE!r}")
        require(iodd["productId"] == identity["productId"],
                f"IODD productId {iodd['productId']!r} != expected {identity['productId']!r}")
        require(RUNNER_PROFILE in profiles, f"fixture has no {RUNNER_PROFILE!r} profile")
        require(IODD_PROFILE in profiles, f"fixture has no {IODD_PROFILE!r} profile")
        runner, reference = profiles[RUNNER_PROFILE], profiles[IODD_PROFILE]
        require(runner["identity"] == reference["identity"],
                f"{RUNNER_PROFILE} must reuse the {IODD_PROFILE} identity "
                f"({runner['identity']} vs {reference['identity']})")
        iodd_pd = (iodd["processData"]["in"], iodd["processData"]["out"])
        for name, profile in ((RUNNER_PROFILE, runner), (IODD_PROFILE, reference)):
            require((profile["pdIn"], profile["pdOut"]) == iodd_pd,
                    f"{name} profile PD {profile['pdIn']}/{profile['pdOut']} != IODD "
                    f"{iodd_pd[0]}/{iodd_pd[1]}")

        variables = iodd["variables"]
        test_config = iodd["testConfig"]
        for name in ("Config1", "Config2", "Config3"):
            require(name in test_config, f"IODD Test section has no {name}")
            require(test_config[name]["index"] in variables,
                    f"IODD {name} index {test_config[name]['index']} is not a declared variable")
        test_indexes = {entry["index"] for entry in test_config.values()}
        config4 = [spec for index, spec in sorted(variables.items()) if index not in test_indexes]
        require(config4, "IODD declares no Config4 block parameters")
        require(all(spec["access"] == "rw" for spec in variables.values()),
                "IODD parameter access rights are not all rw")

        link.startup()

        # 0090: DPP1 MinCycleTime equals the PhysicalLayer value.
        min_cycle = link.page_read(0x02)
        require((min_cycle >> 6) < 3, f"0090 reserved time base {min_cycle:#04x}")
        require(decode_cycle_time(min_cycle) == iodd["physical"]["minCycleTime"],
                f"0090 MinCycleTime {decode_cycle_time(min_cycle)} != "
                f"{iodd['physical']['minCycleTime']}")

        # 0091: DPP1 M-sequenceCapability equals the PhysicalLayer value.
        mseq = link.page_read(0x03)
        require((mseq & 0xC0) == 0, f"0091 reserved bits {mseq:#04x}")
        require(mseq == iodd["physical"]["mSequenceCapability"],
                f"0091 M-sequenceCapability {mseq:#04x} != "
                f"{iodd['physical']['mSequenceCapability']:#04x}")
        require((mseq & 0x3E) == 0,
                f"0091 IODD/runner is not the {RUNNER_PROFILE} fixture: {mseq:#04x}")

        # 0092: DPP1 RevisionID derived from iolinkRevision.
        revision_byte = link.page_read(0x04)
        require(revision_byte == iodd["revisionByte"],
                f"0092 RevisionID 0x{revision_byte:02X} != 0x{iodd['revisionByte']:02X}")
        # 0093/0094: process-data lengths from the IODD bit lengths.
        require(link.page_read(0x05) == encode_pd(iodd["processData"]["in"]),
                "0093 PDIn encoding")
        require(link.page_read(0x06) == encode_pd(iodd["processData"]["out"]),
                "0094 PDOut encoding")

        # 0114-0121: identity strings (text lives in the JSON oracle; the IODD
        # does not repeat the runtime values).
        strings = {
            0x0010: identity["vendorName"],
            0x0011: identity["vendorText"],
            0x0012: identity["productName"],
            0x0013: iodd["productId"],
            0x0014: identity["productText"],
            0x0015: identity["serialNumber"],
            0x0016: identity["hardwareRevision"],
            0x0017: identity["firmwareRevision"],
        }
        for index, value in strings.items():
            got = payload(link.isdu_read(index)).decode("utf-8")
            require(got == value, f"identity 0x{index:04X}: {got!r} != {value!r}")

        # TC_Device_Identification: VendorID/DeviceID from the IODD; ProductID is
        # covered by the identity-string check above.
        vendor_id = (link.page_read(0x07) << 8) | link.page_read(0x08)
        device_id = (link.page_read(0x09) << 16) | (link.page_read(0x0A) << 8) | link.page_read(0x0B)
        require(vendor_id == iodd["vendorId"],
                f"0095 VendorID 0x{vendor_id:04X} != 0x{iodd['vendorId']:04X}")
        require(vendor_id in identity["assignedVendorIds"],
                f"0095 VendorID 0x{vendor_id:04X} not in the assigned set")
        require(device_id == iodd["deviceId"],
                f"0096 DeviceID 0x{device_id:06X} != 0x{iodd['deviceId']:06X}")

        # 0141/0142: fixed-length Config1 underrun/overrun, length from the IODD.
        cfg1 = variables[test_config["Config1"]["index"]]
        cfg2 = variables[test_config["Config2"]["index"]]
        cfg3 = variables[test_config["Config3"]["index"]]
        err = link.isdu_write(cfg1["index"], 0, bytes([0x11] * (cfg1["octets"] - 1)))
        require(len(err) == 4 and err[2] == 0x34, f"0141: {err.hex()}")
        err = link.isdu_write(cfg1["index"], 0, bytes([0x22] * (cfg1["octets"] + 1)))
        require(len(err) == 4 and err[2] == 0x33, f"0142: {err.hex()}")

        # 0151: every declared parameter keeps the IODD length and default.
        for spec in variables.values():
            got = payload(link.isdu_read(spec["index"]))
            require(len(got) == spec["octets"],
                    f"0151 parameter 0x{spec['index']:04X} length {len(got)} != {spec['octets']}")
        require(len(test_config["Config1"]["value"]) == 1,
                "0151 Config1 testValue is not a single default octet")
        require(payload(link.isdu_read(cfg1["index"])) ==
                test_config["Config1"]["value"] * cfg1["octets"],
                "0151 Config1 default does not repeat the IODD testValue")
        require(len(test_config["Config2"]["value"]) == cfg2["octets"],
                "0151 Config2 testValue width differs from the declared variable")
        require(payload(link.isdu_read(cfg2["index"])) == test_config["Config2"]["value"],
                "0151 Config2 default differs from the IODD testValue")
        require(len(test_config["Config3"]["value"]) <= cfg3["octets"],
                "0151 Config3 testValue exceeds the declared variable")

        # 0152: write/read verification for Config2 and one Config4 block.
        value2 = bytes([0x12, 0x34])
        require(len(value2) == cfg2["octets"],
                f"Config2 write value width {len(value2)} != {cfg2['octets']}")
        require(link.isdu_write(cfg2["index"], 0, value2)[0] == 0x52, "Config2 write")
        require(payload(link.isdu_read(cfg2["index"])) == value2, "Config2 readback")
        block = bytes([0xA5] * config4[0]["octets"])
        require(link.isdu_write(config4[0]["index"], 0, block)[0] == 0x52, "Config4 write")
        require(payload(link.isdu_read(config4[0]["index"])) == block, "Config4 readback")

        # 0157: index-vs-subindex consistency of the DataStorageIndex record.
        record = payload(link.isdu_read(0x0003))
        require(len(record) >= 12, f"0157 DataStorageIndex record length {len(record)}")
        state = record[1]
        size = int.from_bytes(record[2:6], "big")
        checksum = int.from_bytes(record[6:10], "big")
        index_list = record[10:]
        require(payload(link.isdu_read(0x0003, 0x02)) == bytes([state]),
                "0157 state/sub0 mismatch")
        require(int.from_bytes(payload(link.isdu_read(0x0003, 0x03)), "big") == size,
                "0157 size/sub0 mismatch")
        require(int.from_bytes(payload(link.isdu_read(0x0003, 0x04)), "big") == checksum,
                "0157 checksum/sub0 mismatch")
        require(payload(link.isdu_read(0x0003, 0x05)) == index_list,
                "0157 Index_List/sub0 mismatch")

        # 0157: all Config4 block objects keep their own length and content.
        for i, spec in enumerate(config4):
            block = bytes([0x70 + i] * spec["octets"])
            require(link.isdu_write(spec["index"], 0, block)[0] == 0x52,
                    f"0157 Config4 write 0x{spec['index']:04X}")
            readback = payload(link.isdu_read(spec["index"]))
            require(readback == block, f"0157 Config4 0x{spec['index']:04X} readback")
        checksum = int.from_bytes(payload(link.isdu_read(0x0003, 0x04)), "big")
        record = payload(link.isdu_read(0x0003))
        require(int.from_bytes(record[6:10], "big") == checksum,
                "0157 checksum not refreshed after the block writes")
        print("cases: 0090 0091 0092 0093 0094 0095 0096 0114-0121 "
              "0141 0142 0151 0152 0157")
    except Exception as exc:  # noqa: BLE001 - command-line runner
        print(f"FAIL: {exc}", file=sys.stderr)
        return 1
    finally:
        link.close()
    print("PASS: conformance device synthetic IODD oracle")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
