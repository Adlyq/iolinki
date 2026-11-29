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


if __name__ == '__main__':
    unittest.main()
