#!/usr/bin/env python3
"""对象字典 → IODD 导出契约。

参数的事实源是 C 对象字典表，IODD 只是导出物。本测试锁定
examples/switching_sensor 的 C 表与随附 IODD 在参数语义上一致，
并确认生成器确实使用表项（而不是任何 JSON 变量）生成每个属性。

导出编译配置由调用方显式给出：这里必须传编译器、目标三元组与 include，
生成器不猜宿主 ABI，也不读取 `compile_commands.json`。
"""
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))

import iodd_extract  # noqa: E402
import iodd_gen  # noqa: E402

XSI_TYPE = '{http://www.w3.org/2001/XMLSchema-instance}type'

# 与 tools/test_iodd_cli.py 相同的显式配置；可用环境变量指向别的工具链。
CC = os.environ.get('IODD_CC', 'clang')
TARGET = os.environ.get('IODD_TARGET', 'arm-none-eabi')


def build_config(*include_dirs):
    """显式导出配置：编译器、目标与每一项 include 都由调用方给出。"""
    flags = ['-I' + str(ROOT / 'include')] + ['-I' + str(directory) for directory in include_dirs]
    return iodd_extract.BuildConfig(CC, TARGET, flags)


def strip_namespaces(root):
    for element in root.iter():
        element.tag = element.tag.split('}')[-1]


class OdIoddExport(unittest.TestCase):
    def setUp(self):
        self.od_source = ROOT / 'examples/switching_sensor/switching_sensor_od.c'
        self.config_path = ROOT / 'examples/switching_sensor/device.json'
        self.shipped_xml = ROOT / 'examples/switching_sensor/device.xml'
        self.build = build_config(self.od_source.parent)
        self.variables = iodd_gen.parse_od_source(self.od_source, self.build)
        self.config = json.loads(self.config_path.read_text())

    def _shipped(self):
        root = ET.fromstring(self.shipped_xml.read_bytes())
        strip_namespaces(root)
        texts = {node.get('id'): node.get('value') for node in root.iter('Text')}
        variables = {}
        for node in root.iter('Variable'):
            datatype = node.find('Datatype')
            entry = {
                'accessRights': node.get('accessRights'),
                'defaultValue': node.get('defaultValue'),
                'datatype': datatype.get(XSI_TYPE),
                'bitLength': int(datatype.get('bitLength')),
                'name': texts[node.find('Name').get('textId')],
            }
            single = datatype.find('SingleValue')
            if single is not None:
                entry['lowerValue'] = entry['upperValue'] = int(single.get('value'))
            else:
                value_range = datatype.find('ValueRange')
                entry['lowerValue'] = int(value_range.get('lowerValue'))
                entry['upperValue'] = int(value_range.get('upperValue'))
            variables[int(node.get('index'))] = entry
        return variables

    def _variable(self, root, index):
        for variable in root.iter('Variable'):
            if variable.get('index') == str(index):
                return variable
        self.fail(f'variable index {index} missing from the generated IODD')

    def test_c_table_matches_the_shipped_iodd(self):
        shipped = self._shipped()
        self.assertEqual(sorted(shipped), [v['index'] for v in self.variables])
        for table in self.variables:
            msg = f'index {table["index"]}'
            iodd = shipped[table['index']]
            self.assertEqual(table['name'], iodd['name'], msg)
            self.assertEqual(table['datatype'], iodd['datatype'], msg)
            self.assertEqual(table['bitLength'], iodd['bitLength'], msg)
            self.assertEqual(table['accessRights'], iodd['accessRights'], msg)
            expected_default = table.get('defaultValue')
            expected_default = None if expected_default is None else str(expected_default)
            self.assertEqual(expected_default, iodd['defaultValue'], msg)
            self.assertEqual(table['lowerValue'], iodd['lowerValue'], msg)
            self.assertEqual(table['upperValue'], iodd['upperValue'], msg)

    def test_generator_exports_table_variables(self):
        xml = iodd_gen.generate_bytes(
            self.config, iodd_gen.load_od_variables([(self.od_source, self.build)]))
        root = ET.fromstring(xml)
        strip_namespaces(root)
        for table in self.variables:
            msg = f'index {table["index"]}'
            variable = self._variable(root, table['index'])
            self.assertEqual(variable.get('accessRights'), table['accessRights'], msg)
            datatype = variable.find('Datatype')
            self.assertIsNotNone(datatype, msg)
            self.assertEqual(datatype.get(XSI_TYPE), table['datatype'], msg)
            self.assertEqual(int(datatype.get('bitLength')), table['bitLength'], msg)
            if 'defaultValue' in table:
                self.assertEqual(variable.get('defaultValue'), str(table['defaultValue']), msg)
            else:
                self.assertIsNone(variable.get('defaultValue'), msg)
            if table['lowerValue'] == table['upperValue']:
                single = datatype.find('SingleValue')
                self.assertIsNotNone(single, msg)
                self.assertEqual(int(single.get('value')), table['lowerValue'], msg)
            else:
                value_range = datatype.find('ValueRange')
                self.assertIsNotNone(value_range, msg)
                self.assertEqual(int(value_range.get('lowerValue')), table['lowerValue'], msg)
                self.assertEqual(int(value_range.get('upperValue')), table['upperValue'], msg)

    def test_json_variables_are_rejected(self):
        with self.assertRaisesRegex(ValueError, 'C object dictionary'):
            iodd_gen.generate_bytes(dict(self.config, variables=[]), [])

    def test_od_source_needs_an_explicit_compilation_context(self):
        """没有编译配置时不出结果：不猜宿主 ABI，也没有默认配置。"""
        with self.assertRaises(TypeError):
            iodd_gen.parse_od_source(self.od_source)
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'compiler path'):
            iodd_extract.BuildConfig('', TARGET, ['-I' + str(ROOT / 'include')])
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'target triple'):
            iodd_extract.BuildConfig(CC, '', ['-I' + str(ROOT / 'include')])

    def test_duplicate_index_is_rejected(self):
        table = ('IOLINK_OD_STORAGE_SCALAR(%s, &g_value, IOLINK_OD_ACCESS_RW, '
                 'IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, '
                 '0U, 1U, 0U, "%s", NULL, NULL),\n')
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'duplicate.c'
            path.write_text('#include "iolinki/od.h"\nstatic uint16_t g_value;\n'
                            'static const iolink_od_entry_t t[] = {\n'
                            '#define IDX 0x0100U\n' + table % ('IDX', 'A') + table % ('IDX', 'B')
                            + '};\n')
            with self.assertRaisesRegex(ValueError, 'duplicate variable index'):
                iodd_gen.parse_od_source(path, self.build)

    def test_exported_bytes_keep_the_protocol_length(self):
        """bytes 的 bitLength 来自协议长度上限，不是指针大小或容量。"""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'bytes.c'
            path.write_text('#include "iolinki/od.h"\n'
                            'static uint8_t g_tag[8];\n'
                            'static uint8_t g_tag_len;\n'
                            'static const iolink_od_entry_t t[] = {\n'
                            '    IOLINK_OD_STORAGE_BYTES(0x0100U, g_tag, sizeof(g_tag), &g_tag_len,\n'
                            '                           IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE,\n'
                            '                           IOLINK_OD_STORAGE_VOLATILE, 4U, "Tag", NULL, '
                            'NULL),\n'
                            '};\n')
            variables = iodd_gen.parse_od_source(path, self.build)
        self.assertEqual([(v['datatype'], v['bitLength'], v['accessRights']) for v in variables],
                         [('OctetStringT', 32, 'rw')])
        self.assertNotIn('defaultValue', variables[0])


EXPORT_INCLUDE = ['-I' + str(ROOT / 'include')]

# 负例直接写裸常量结构体：宏的编译期断言先拦住它们，就测不到提取规则本身。
EXPORT_STUBS = (
    'static iolink_result_t stub_read(iolink_app_t* self, const iolink_od_entry_t* entry,\n'
    '                                 uint8_t* out, size_t cap)\n'
    '{\n'
    '    (void) self;\n'
    '    (void) entry;\n'
    '    (void) out;\n'
    '    (void) cap;\n'
    '    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);\n'
    '}\n'
    'static iolink_result_t stub_write(iolink_app_t* self, const iolink_od_entry_t* entry,\n'
    '                                  uint8_t subindex, const uint8_t* data, size_t len)\n'
    '{\n'
    '    (void) self;\n'
    '    (void) entry;\n'
    '    (void) subindex;\n'
    '    (void) data;\n'
    '    (void) len;\n'
    '    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);\n'
    '}\n'
    'static iolink_result_t stub_validate(iolink_app_t* self, const iolink_od_entry_t* entry,\n'
    '                                     const uint8_t* data, size_t len)\n'
    '{\n'
    '    (void) self;\n'
    '    (void) entry;\n'
    '    (void) data;\n'
    '    (void) len;\n'
    '    return iolink_result_ok(0U);\n'
    '}\n'
    'static void stub_change(iolink_app_t* self, const iolink_od_entry_t* entry,\n'
    '                        const uint8_t* data, size_t len)\n'
    '{\n'
    '    (void) self;\n'
    '    (void) entry;\n'
    '    (void) data;\n'
    '    (void) len;\n'
    '}\n'
    'static uint16_t g_value;\n'
    'static uint32_t g_word;\n'
    'static uint8_t g_flag;\n'
)


def bare_entry(fields):
    return '{' + ', '.join(f'.{name} = {value}' for name, value in fields.items()) + '}'


def bare_scalar(**overrides):
    fields = {
        'index': '0x0100U',
        'datatype': 'IOLINK_OD_DT_U16',
        'access': 'IOLINK_OD_ACCESS_RW',
        'write_semantics': 'IOLINK_OD_WRITE_VOLATILE',
        'storage': 'IOLINK_OD_STORAGE_VOLATILE',
        'backend': 'IOLINK_OD_BACKEND_STORAGE',
        'u.storage': '{.value = (uint8_t *) &g_value}',
        'range_min': '0U',
        'range_max': '10U',
        'scalar_default': '0U',
        'name': '"T"',
    }
    fields.update(overrides)
    return bare_entry(fields)


def bare_handler(**overrides):
    fields = {
        'index': '0x0100U',
        'datatype': 'IOLINK_OD_DT_U8',
        'access': '0U',
        'write_semantics': 'IOLINK_OD_WRITE_VOLATILE',
        'storage': 'IOLINK_OD_STORAGE_VOLATILE',
        'backend': 'IOLINK_OD_BACKEND_HANDLER',
        'u.handler': '{.read = stub_read, .write = stub_write}',
        'range_min': '0U',
        'range_max': '10U',
        'scalar_default': '0U',
        'name': '"T"',
    }
    fields.update(overrides)
    return bare_entry(fields)


class OdIoddExtractionRules(unittest.TestCase):
    """提取规则必须与初始化期自检一致，且只接受编译器能确定的值。"""

    def extract_source(self, text, *, extra='', cflags=(), target=None):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'od.c'
            path.write_text(text)
            config = iodd_extract.BuildConfig(CC, target or TARGET,
                                              EXPORT_INCLUDE + list(cflags))
            return iodd_extract.extract(path, config)

    def extract_entries(self, *entries, extra='', cflags=(), target=None):
        text = ('#include "iolinki/od.h"\n' + EXPORT_STUBS + extra +
                'static const iolink_od_entry_t t[] = {\n' + ',\n'.join(entries) + '\n};\n')
        return self.extract_source(text, extra='', cflags=cflags, target=target)

    def test_storage_access_mask_accepts_exactly_the_permission_combinations(self):
        for mask, rights in {'1U': 'ro', '2U': 'wo', '3U': 'rw', '6U': 'wo',
                             '7U': 'rw'}.items():
            with self.subTest(mask=mask):
                variable, = self.extract_entries(bare_scalar(access=mask))
                self.assertEqual(variable['accessRights'], rights)

    def test_storage_access_mask_rejections_name_the_broken_rule(self):
        cases = {
            '5U': 'LOCK_PARAM without WRITE',
            '4U': 'LOCK_PARAM without WRITE',
            '9U': 'bits outside READ, WRITE and LOCK_PARAM',
            '8U': 'bits outside READ, WRITE and LOCK_PARAM',
            '0U': 'no access direction',
        }
        for mask, reason in cases.items():
            with self.subTest(mask=mask):
                with self.assertRaisesRegex(iodd_extract.ExtractionError, reason):
                    self.extract_entries(bare_scalar(access=mask))

    def test_handler_access_is_only_the_parameter_lock_policy(self):
        variable, = self.extract_entries(bare_handler(access='4U', **{'u.handler': '{.read = stub_read}'}))
        self.assertEqual(variable['accessRights'], 'ro')
        for policy in ('8U', '1U', '6U'):
            with self.subTest(policy=policy):
                with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                            'Parameter lock policy'):
                    self.extract_entries(bare_handler(access=policy))

    def test_read_only_entries_reject_write_hooks(self):
        for entry in (bare_scalar(access='1U', validate='stub_validate'),
                      bare_scalar(access='1U', on_change='stub_change'),
                      bare_handler(access='0U', **{'u.handler': '{.read = stub_read}',
                                                   'validate': 'stub_validate'})):
            with self.subTest(entry=entry):
                with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                            'read-only but binds'):
                    self.extract_entries(entry)

    def test_trigger_entries_do_not_store_and_need_an_action(self):
        with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                    'TRIGGER entry declares storage DS'):
            self.extract_entries(bare_scalar(write_semantics='IOLINK_OD_WRITE_TRIGGER',
                                             storage='IOLINK_OD_STORAGE_DS',
                                             on_change='stub_change'))
        with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                    'TRIGGER entry has no on_change action'):
            self.extract_entries(bare_scalar(write_semantics='IOLINK_OD_WRITE_TRIGGER'))
        with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                    'TRIGGER entry declares a write callback'):
            self.extract_entries(bare_handler(write_semantics='IOLINK_OD_WRITE_TRIGGER',
                                              on_change='stub_change'))
        variable, = self.extract_entries(
            bare_scalar(write_semantics='IOLINK_OD_WRITE_TRIGGER', range_min='1U',
                        range_max='1U', scalar_default='0U', on_change='stub_change'))
        self.assertEqual(variable['accessRights'], 'rw')
        self.assertNotIn('defaultValue', variable)

    def test_scalar_bounds_follow_the_codec(self):
        cases = (
            (bare_scalar(datatype='IOLINK_OD_DT_U8', range_max='0x100U'),
             'upper bound 256 exceeds the U8 maximum 255'),
            (bare_scalar(range_min='10U', range_max='5U'),
             'lower bound 10 exceeds upper bound 5'),
            (bare_scalar(datatype='IOLINK_OD_DT_BOOL', range_max='2U'),
             'upper bound 2 exceeds the BOOL maximum 1'),
            (bare_scalar(range_max='10U', scalar_default='50U'), 'default value 50 outside'),
        )
        for entry, reason in cases:
            with self.subTest(reason=reason):
                with self.assertRaisesRegex(iodd_extract.ExtractionError, reason):
                    self.extract_entries(entry)

    def test_unknown_field_codes_are_rejected(self):
        for overrides, reason in [
            ({'storage': '2U'}, 'unknown storage code'),
            ({'datatype': '7U'}, 'unknown datatype code'),
            ({'write_semantics': '3U'}, 'unknown write semantics'),
            ({'backend': '2U'}, 'unknown backend'),
        ]:
            with self.subTest(reason=reason):
                with self.assertRaisesRegex(iodd_extract.ExtractionError, reason):
                    self.extract_entries(bare_scalar(**overrides))

    def test_storage_entries_need_their_data_pointers(self):
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'no value pointer'):
            self.extract_entries(bare_scalar(**{'u.storage': '{.value = NULL}'}))
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'no current-length pointer'):
            self.extract_entries(
                bare_scalar(datatype='IOLINK_OD_DT_OCTET_STRING', block_len='4U',
                            capacity='8U',
                            **{'u.storage': '{.value = g_tag, .str_len = NULL}'}),
                extra='static uint8_t g_tag[8];\n')

    def test_application_entries_cannot_reuse_builtin_handlers(self):
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'reuses built-in handler'):
            self.extract_entries(bare_scalar(handler='IOLINK_OD_HANDLER_SYSTEM_COMMAND'))

    def test_index_rules_mirror_the_validator(self):
        for index in ('0x0004U', '0x001CU', '0x00FFU'):
            with self.subTest(index=index):
                with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                            'reserved by Table B.8'):
                    self.extract_entries(bare_scalar(index=index))
        for index in ('0x0001U', '0x0020U'):
            with self.subTest(index=index):
                with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                            'standard object index'):
                    self.extract_entries(bare_scalar(index=index))
        variable, = self.extract_entries(bare_scalar(index='0x0018U'))
        self.assertEqual(variable['index'], 0x0018)

    def test_subindex_entries_are_not_expressible(self):
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'no subindex attribute'):
            self.extract_entries(bare_scalar(subindex='1U'))
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'no subindex attribute'):
            self.extract_entries(bare_scalar(max_subindex='2U'))
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'no subindex attribute'):
            self.extract_entries(bare_scalar(index='0x0100U', subindex='1U'),
                                 bare_scalar(index='0x0100U', subindex='2U'))

    def test_diagnostic_priority_matches_the_validator(self):
        cases = (
            (bare_scalar(access='0U', validate='stub_validate'), 'no access direction'),
            (bare_scalar(access='8U', validate='stub_validate'), 'bits outside'),
            (bare_scalar(access='4U', validate='stub_validate'), 'LOCK_PARAM without WRITE'),
            (bare_scalar(access='5U', validate='stub_validate'), 'LOCK_PARAM without WRITE'),
            (bare_handler(access='4U', validate='stub_validate',
                          **{'u.handler': '{.read = NULL, .write = NULL}'}),
             'no access direction'),
            (bare_scalar(write_semantics='IOLINK_OD_WRITE_TRIGGER',
                         storage='IOLINK_OD_STORAGE_DS'),
             'TRIGGER entry declares storage DS'),
        )
        for entry, reason in cases:
            with self.subTest(reason=reason):
                with self.assertRaisesRegex(iodd_extract.ExtractionError, reason):
                    self.extract_entries(entry)

    def test_entry_name_is_read_from_the_name_field(self):
        extra = ('static const char k_name[] = "ArrayName";\n'
                 '#define ENTRY_NAME "MacroName"\n')
        decoy = ('{.index = 0x0104U, .datatype = IOLINK_OD_DT_U16, '
                 '.access = IOLINK_OD_ACCESS_RW, .write_semantics = IOLINK_OD_WRITE_VOLATILE, '
                 '.storage = IOLINK_OD_STORAGE_VOLATILE, .backend = IOLINK_OD_BACKEND_STORAGE, '
                 '.u.storage = {.value = (uint8_t *) &g_value}, '
                 '.block_default = (const uint8_t *) "decoy", .range_min = 0U, '
                 '.range_max = 10U, .name = "Real"}')
        variables = self.extract_entries(
            bare_scalar(index='0x0100U', name='"xName" + 1'),
            bare_scalar(index='0x0101U', name='k_name + 5'),
            bare_scalar(index='0x0102U', name='ENTRY_NAME'),
            bare_scalar(index='0x0103U', name='(0 ? "Wrong" : "Chosen")'),
            decoy,
            extra=extra)
        self.assertEqual([v['name'] for v in variables],
                         ['Name', 'Name', 'MacroName', 'Chosen', 'Real'])

    def test_entry_name_must_be_a_compile_time_string(self):
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'not a compile-time string'):
            self.extract_entries(bare_scalar(name='g_external_name'),
                                 extra='extern char g_external_name[];\n')
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'the entry name is NULL'):
            self.extract_entries(bare_scalar(name='NULL'))

    def test_entry_names_decode_as_utf8(self):
        variables = self.extract_entries(
            bare_scalar(index='0x0100U', name='"温度"'),
            bare_scalar(index='0x0101U', name='"caf\\xc3\\xa9"'),
            bare_scalar(index='0x0102U', name='"温度" + 3'),
            bare_scalar(index='0x0103U', name='"na\\xc3\\xafve"'))
        self.assertEqual([v['name'] for v in variables],
                         ['温度', 'café', '度', 'naïve'])

    def test_entry_names_reject_invalid_utf8(self):
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'not valid UTF-8'):
            self.extract_entries(bare_scalar(name='"bad\\xff"'))
        with self.assertRaisesRegex(iodd_extract.ExtractionError, 'invalid start byte'):
            self.extract_entries(bare_scalar(name='"温度" + 1'))

    def test_non_utf8_execution_charset_is_rejected(self):
        for flags in (['-fexec-charset=ISO-8859-1'], ['-fexec-charset', 'latin1']):
            with self.subTest(flags=flags):
                with self.assertRaisesRegex(iodd_extract.ExtractionError,
                                            'execution character set'):
                    self.extract_entries(bare_scalar(), cflags=flags)
        self.assertEqual([v['name'] for v in
                          self.extract_entries(bare_scalar(), cflags=['-fexec-charset=UTF-8'])],
                         ['T'])

    def test_extraction_uses_the_caller_preprocessing_configuration(self):
        source = (
            '#include "iolinki/od.h"\n'
            'static uint16_t g_value;\n'
            'static uint8_t g_flag;\n'
            'static const iolink_od_entry_t t[] = {\n'
            '#if defined(__OPTIMIZE__)\n'
            '    IOLINK_OD_STORAGE_BOOL(0x0100U, &g_flag, IOLINK_OD_ACCESS_RW,\n'
            '                           IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE,\n'
            '                           0U, 1U, 0U, "Optimized", NULL, NULL),\n'
            '#else\n'
            '    IOLINK_OD_STORAGE_SCALAR(0x0101U, &g_value, IOLINK_OD_ACCESS_RW,\n'
            '                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE,\n'
            '                             0U, 100U, 0U, "Plain", NULL, NULL),\n'
            '#endif\n'
            '};\n')
        plain = self.extract_source(source, cflags=['-O0'])
        optimized = self.extract_source(source, cflags=['-O2'])
        self.assertEqual([(v['index'], v['datatype'], v['bitLength'], v['name']) for v in plain],
                         [(0x0101, 'UIntegerT', 16, 'Plain')])
        self.assertEqual(
            [(v['index'], v['datatype'], v['bitLength'], v['name']) for v in optimized],
            [(0x0100, 'BooleanT', 1, 'Optimized')])

    def test_target_abi_does_not_change_the_export(self):
        entries = (
            bare_scalar(index='0x0100U', datatype='IOLINK_OD_DT_U8', range_max='0xFFU',
                        **{'u.storage': '{.value = (uint8_t *) &g_flag}'}),
            bare_scalar(index='0x0101U', datatype='IOLINK_OD_DT_U32', range_max='0xFFFFFFFFU',
                        **{'u.storage': '{.value = (uint8_t *) &g_word}'}),
        )
        arm = self.extract_entries(*entries)
        host = self.extract_entries(*entries, target='x86_64-unknown-linux-gnu')
        self.assertEqual(arm, host)
        self.assertEqual([v['bitLength'] for v in arm], [8, 32])


if __name__ == '__main__':
    unittest.main()
