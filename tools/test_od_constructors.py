import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PREAMBLE = '#include "iolinki/od.h"\n#include <stdint.h>\n'
STORAGE = "IOLINK_OD_STORAGE_VOLATILE"
STORE = "IOLINK_OD_WRITE_STORE"
TRIGGER = "IOLINK_OD_WRITE_TRIGGER"


def scalar(index="0x0100U", pointer="&u8", access="3U", semantics=STORE,
           storage=STORAGE, low="0U", high="255U", default="0U"):
    return (f'IOLINK_OD_STORAGE_SCALAR({index}, {pointer}, {access}, {semantics}, '
            f'{storage}, {low}, {high}, {default}, "Scalar", NULL, NULL)')


def boolean(low="0U", high="1U", default="0U", semantics=STORE, pointer="&u8", access="3U"):
    return (f'IOLINK_OD_STORAGE_BOOL(0x0100U, {pointer}, {access}, {semantics}, {STORAGE}, '
            f'{low}, {high}, {default}, "Bool", NULL, NULL)')


def byte_storage(capacity="sizeof(bytes)", length="8U", access="3U"):
    return (f'IOLINK_OD_STORAGE_BYTES(0x0100U, bytes, {capacity}, &used, {access}, '
            f'{STORE}, {STORAGE}, {length}, "Bytes", NULL, NULL)')


def handler(datatype="IOLINK_OD_DT_U8", policy="0U"):
    return (f'IOLINK_OD_HANDLER_SCALAR(0x0100U, {datatype}, {policy}, {STORE}, '
            f'{STORAGE}, 0U, 1U, 0U, "Handler", NULL, NULL, NULL, NULL)')


def cases():
    result = [
        ("scalar_u8", scalar(), None),
        ("scalar_u16", scalar(pointer="&u16", high="65535U"), None),
        ("scalar_u32", scalar(pointer="&u32", high="UINT32_MAX"), None),
        ("bool", boolean(), None),
        ("bytes", byte_storage(), None),
        ("readonly_empty_protocol", byte_storage(length="0U", access="1U"), None),
        ("readonly_missing_capacity", byte_storage(capacity="0U", length="0U", access="1U"),
         "(0U > 0U)"),
        ("handler_scalar", handler(), None),
        ("handler_bytes", 'IOLINK_OD_HANDLER_BYTES(0x0100U, 0U, '
         f'{STORE}, {STORAGE}, 8U, "HandlerBytes", NULL, NULL, NULL, NULL)', None),
        ("bool_trigger_default_2", boolean(default="2U", semantics=TRIGGER), None),
        ("trigger_default_outside_range", scalar(low="1U", high="1U", semantics=TRIGGER), None),
        ("bool_negative_low_signed", boolean(low="-1", high="1"),
         "IOLINK_OD_DETAIL_BOOL_RANGE_OK(-1, 1)"),
        ("bool_negative_low_unsigned", boolean(low="-1", high="1U"),
         "IOLINK_OD_DETAIL_BOOL_RANGE_OK(-1, 1U)"),
        ("bool_high_2", boolean(high="2U"), "IOLINK_OD_DETAIL_BOOL_RANGE_OK(0U, 2U)"),
        ("bool_store_default_2", boolean(default="2U"),
         f"IOLINK_OD_DETAIL_BOOL_DEFAULT_OK({STORE}, 2U)"),
        ("bool_volatile_default_2", boolean(default="2U", semantics="IOLINK_OD_WRITE_VOLATILE"),
         "IOLINK_OD_DETAIL_BOOL_DEFAULT_OK(IOLINK_OD_WRITE_VOLATILE, 2U)"),
        ("scalar_width_8", scalar(pointer="&u64", high="1U"),
         "IOLINK_OD_DETAIL_SCALAR_WIDTH_OK(&u64)"),
        ("bool_width_2", boolean(pointer="&u16"), "IOLINK_OD_DETAIL_BOOL_WIDTH_OK(&u16)"),
        ("scalar_range_overflow", scalar(high="256U"),
         "IOLINK_OD_DETAIL_DT_RANGE_OK(IOLINK_OD_DT_U8, 256U)"),
        ("scalar_default_below_min", scalar(low="1U"),
         f"IOLINK_OD_DETAIL_DEFAULT_IN_RANGE_OK({STORE}, 1U, 255U, 0U)"),
        ("negative_capacity", byte_storage(capacity="-1"), "IOLINK_OD_DETAIL_FITS_SIZE(-1)"),
        ("capacity_below_protocol", byte_storage(capacity="4U"),
         "IOLINK_OD_DETAIL_BYTES_FIT_OK(8U, 4U)"),
        ("protocol_length_256", byte_storage(length="256U"), "IOLINK_OD_DETAIL_FITS_U8(256U)"),
        ("writable_bytes_unbounded", byte_storage(length="0U"),
         "IOLINK_OD_DETAIL_BYTES_BOUND_OK(3U, 0U)"),
        ("negative_datatype", handler(datatype="-256"),
         "IOLINK_OD_DETAIL_HANDLER_DATATYPE_OK(-256)"),
        ("unknown_datatype", handler(datatype="IOLINK_OD_DT_COUNT"),
         "IOLINK_OD_DETAIL_HANDLER_DATATYPE_OK(IOLINK_OD_DT_COUNT)"),
        ("handler_direction_policy", handler(policy="3U"),
         "IOLINK_OD_DETAIL_ACCESS_POLICY_OK(3U)"),
        ("unknown_semantics", scalar(semantics="3U"), "IOLINK_OD_DETAIL_SEMANTICS_ENUM_OK(3U)"),
        ("unknown_storage", scalar(storage="2U"), "IOLINK_OD_DETAIL_STORAGE_ENUM_OK(2U)"),
        ("trigger_ds", scalar(semantics=TRIGGER, storage="IOLINK_OD_STORAGE_DS"),
         f"IOLINK_OD_DETAIL_TRIGGER_STORAGE_OK({TRIGGER}, IOLINK_OD_STORAGE_DS)"),
        ("unknown_access_bit", scalar(access="9U"), "IOLINK_OD_DETAIL_ACCESS_MASK_OK(9U)"),
        ("index_narrowing", scalar(index="0x10040U"), "IOLINK_OD_DETAIL_FITS_U16(0x10040U)"),
        ("access_narrowing", scalar(access="0x101U"), "IOLINK_OD_DETAIL_FITS_U8(0x101U)"),
    ]
    # 锁策略位：1 档（默认）合法；IOLINK_FEATURE_ACCESS_LOCKS=0 时镜像里没有
    # 0x000C，构造器必须编译期拒绝，而不是留下永远放行的死配置。
    result.extend([
        ("lock_param_scalar_accepted", scalar(access="7U"), None),
        ("lock_policy_handler_accepted",
         handler(policy="IOLINK_OD_ACCESS_LOCK_PARAM"), None),
        ("lock_param_scalar_rejected_trimmed", scalar(access="7U"),
         "IOLINK_OD_DETAIL_LOCK_IMPL_OK(7U)", ("IOLINK_FEATURE_ACCESS_LOCKS=0",)),
        ("lock_param_bool_rejected_trimmed", boolean(access="7U"),
         "IOLINK_OD_DETAIL_LOCK_IMPL_OK(7U)", ("IOLINK_FEATURE_ACCESS_LOCKS=0",)),
        ("lock_param_bytes_rejected_trimmed", byte_storage(access="7U"),
         "IOLINK_OD_DETAIL_LOCK_IMPL_OK(7U)", ("IOLINK_FEATURE_ACCESS_LOCKS=0",)),
        ("lock_policy_handler_rejected_trimmed",
         handler(policy="IOLINK_OD_ACCESS_LOCK_PARAM"),
         "IOLINK_OD_DETAIL_LOCK_IMPL_OK(IOLINK_OD_ACCESS_LOCK_PARAM)",
         ("IOLINK_FEATURE_ACCESS_LOCKS=0",)),
        ("lock_policy_handler_bytes_rejected_trimmed",
         'IOLINK_OD_HANDLER_BYTES(0x0100U, IOLINK_OD_ACCESS_LOCK_PARAM, '
         f'{STORE}, {STORAGE}, 8U, "HandlerBytes", NULL, NULL, NULL, NULL)',
         "IOLINK_OD_DETAIL_LOCK_IMPL_OK(IOLINK_OD_ACCESS_LOCK_PARAM)",
         ("IOLINK_FEATURE_ACCESS_LOCKS=0",)),
    ])
    for index in ("0x0005U", "0x001DU", "0x00FFU"):
        result.append((f"reserved_{index}", scalar(index=index),
                       f"IOLINK_OD_DETAIL_INDEX_OK({index})"))
    for access in range(8):
        valid = access in (1, 2, 3, 6, 7)
        result.append((f"storage_access_{access}", scalar(access=f"{access}U"),
                       None if valid else f"IOLINK_OD_DETAIL_ACCESS_MASK_OK({access}U)"))
    return result


def compile_source(command, source, path):
    path.write_text(source, encoding="utf-8")
    return subprocess.run(command + [str(path)], capture_output=True, text=True, timeout=30,
                          env={**os.environ, "LC_ALL": "C"})


def run(compiler, standard, directory, target):
    command = [compiler, f"-std={standard}", "-Wall", "-Wextra", "-Wpedantic", "-Werror",
               "-Wconversion", "-Wshadow", "-I", str(ROOT / "include"), "-fsyntax-only"]
    if target:
        command.append(f"--target={target}")
    path = directory / "constructor.c"
    declarations = ("uint8_t u8, bytes[512], used;\nuint16_t u16;\n"
                    "uint32_t u32;\nuint64_t u64;\n")
    control = compile_source(command, PREAMBLE + "int main(void) { return 0; }\n", path)
    if control.returncode:
        raise RuntimeError(f"compiler control failed: {compiler}/{standard}\n{control.stderr}")
    count = 0
    for case in cases():
        name, entry, rejected_rule = case[0], case[1], case[2]
        defines = case[3] if len(case) > 3 else ()
        case_command = command + [f"-D{define}" for define in defines]
        source = (PREAMBLE + declarations + f"const iolink_od_entry_t entry = {entry};\n"
                  "int main(void) { return entry.datatype == IOLINK_OD_DT_COUNT; }\n")
        result = compile_source(case_command, source, path)
        if rejected_rule is None:
            if result.returncode:
                raise RuntimeError(f"{name}: expected acceptance\n{result.stderr}")
        else:
            if result.returncode == 0 or not re.search(
                    r"negative[^\n]*width|width[^\n]*negative", result.stderr, re.IGNORECASE):
                raise RuntimeError(f"{name}: missing constructor constraint error\n{result.stderr}")
            attribution = (PREAMBLE + declarations +
                           f"typedef char rejected_{name}[!({rejected_rule}) ? 1 : -1];\n"
                           "int main(void) { return 0; }\n")
            proof = compile_source(case_command, attribution, path)
            if proof.returncode:
                raise RuntimeError(f"{name}: intended constraint did not evaluate false\n{proof.stderr}")
        count += 1
    bounds = (PREAMBLE +
              "typedef char size_max_ok[IOLINK_OD_DETAIL_FITS_SIZE(SIZE_MAX) ? 1 : -1];\n"
              "typedef char negative_size_rejected[!IOLINK_OD_DETAIL_FITS_SIZE(-1) ? 1 : -1];\n"
              "#if SIZE_MAX > INTMAX_MAX\n"
              "typedef char upper_half_ok[IOLINK_OD_DETAIL_FITS_SIZE((uintmax_t)INTMAX_MAX + 1U) ? 1 : -1];\n"
              "#endif\n#if SIZE_MAX < UINTMAX_MAX\n"
              "typedef char size_overflow_rejected[!IOLINK_OD_DETAIL_FITS_SIZE((uintmax_t)SIZE_MAX + 1U) ? 1 : -1];\n"
              "#endif\nint main(void) { return 0; }\n")
    result = compile_source(command, bounds, path)
    if result.returncode:
        raise RuntimeError(f"size_t helper bounds failed\n{result.stderr}")
    print(f"{compiler}/{target or 'default'}/{standard}: "
          f"PASS ({count} constructors plus size_t helper bounds)")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", action="append")
    parser.add_argument("--target")
    args = parser.parse_args()
    if args.target and not args.cc:
        parser.error("--target requires an explicit --cc")
    try:
        with tempfile.TemporaryDirectory(prefix="iolinki-od-constructors-") as temporary:
            for name in args.cc or ["clang", "gcc"]:
                compiler = shutil.which(name)
                if compiler is None:
                    raise RuntimeError(f"required compiler not found: {name}")
                for standard in ("c99", "c11"):
                    run(compiler, standard, Path(temporary), args.target)
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"FAIL: {error}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
