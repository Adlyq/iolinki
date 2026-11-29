import copy
import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
import zipfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / 'tools/iodd_cli.py'
NS = {'i': 'http://www.io-link.com/IODD/2010/10'}

sys.path.insert(0, str(ROOT / 'tools'))
import iodd_extract  # noqa: E402

# 参数只能来自 C 对象字典表；提供 OD 源的示例在此登记。
OD_SOURCES = {
    'switching_sensor': ROOT / 'examples/switching_sensor/switching_sensor_od.c',
    'conformance_device': ROOT / 'examples/conformance_device/conformance_device_od.c',
}

# 导出编译配置由调用方显式给出，工具不猜；测试用的编译器与目标同样显式。
CC = os.environ.get('IODD_CC', 'clang')
TARGET = os.environ.get('IODD_TARGET', 'arm-none-eabi')


def od_flags(*include_dirs, defines=()):
    """`--cflag` 的完整 flag 形式：include 用 `-I<dir>`，define 用 `-DNAME`。

    值以 `-` 开头时必须写成单个 token `--cflag=<flag>`，否则 argparse 会把它
    当成另一个选项。
    """
    flags = ['--cc', CC, '--target', TARGET]
    for directory in include_dirs:
        flags.append('--cflag=-I' + str(directory))
    for define in defines:
        flags.append('--cflag=-D' + define)
    return flags


def storage_scalar(index, ptr='g_value', datatype=None, access='IOLINK_OD_ACCESS_RW',
                   semantics='IOLINK_OD_WRITE_VOLATILE', storage='IOLINK_OD_STORAGE_VOLATILE',
                   low='0U', high='0xFFFFU', default='0U', name='T', validate='NULL',
                   change='NULL'):
    """STORAGE 标量的 datatype 由 `sizeof(*ptr)` 推导，因此这里不传 datatype。"""
    assert datatype is None, 'storage scalars derive the datatype from the object width'
    return (f'IOLINK_OD_STORAGE_SCALAR({index}, &{ptr}, {access}, {semantics}, {storage}, '
            f'{low}, {high}, {default}, "{name}", {validate}, {change})')


SCALAR_OBJECTS = 'static uint16_t g_value;\nstatic uint32_t g_word;\nstatic uint8_t g_flag;\n'


class IoddCLI(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.xml = Path(self.tmp.name) / 'device.xml'
        self.config = json.loads((ROOT / 'examples/switching_sensor/device.json').read_text())
        self.od = OD_SOURCES['switching_sensor']

    def run_cli(self, *args, success=True):
        result = subprocess.run([sys.executable, str(CLI), *map(str, args)], capture_output=True,
                                text=True)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result

    def write_od(self, entries, name='od.c', extra=''):
        path = Path(self.tmp.name) / name
        path.write_text(f'#include "iolinki/od.h"\n{SCALAR_OBJECTS}{extra}'
                        f'static const iolink_od_entry_t t[] = {{{entries}}};\n')
        return path

    def generate(self, config=None, od='default', ok=True):
        path = Path(self.tmp.name) / 'config.json'
        path.write_text(json.dumps(self.config if config is None else config))
        sources = [self.od] if od == 'default' else list(od or [])
        args = ['generate', path, '-o', self.xml]
        if sources:
            includes = [ROOT / 'include'] + [Path(s).parent for s in sources]
            args += od_flags(*dict.fromkeys(includes))
        for source in sources:
            args += ['--od', source]
        return self.run_cli(*args, success=ok)

    def generate_od(self, entries, config=None, ok=True, extra=''):
        return self.generate(config, od=[self.write_od(entries, extra=extra)], ok=ok)

    def example_args(self, name, output=None):
        """一个示例的完整 `generate` 参数：有 OD 源时附带显式编译配置。"""
        args = ['generate', ROOT / f'examples/{name}/device.json', '-o',
                Path(output or self.xml)]
        source = OD_SOURCES.get(name)
        if source is not None:
            args += od_flags(ROOT / 'include', source.parent)
            args += ['--od', source]
        return args

    def od_variables(self, source, *include_dirs, defines=()):
        config = iodd_extract.BuildConfig(CC, TARGET,
                                          ['-I' + str(ROOT / 'include')] +
                                          ['-I' + str(d) for d in include_dirs] +
                                          ['-D' + d for d in defines])
        return iodd_extract.extract(source, config)

    def test_generation_inspection_and_tamper_detection(self):
        self.generate()
        self.run_cli('validate', self.xml)
        info = json.loads(self.run_cli('inspect', self.xml).stdout)
        self.assertEqual(info['deviceId'], 5679)
        self.assertEqual([v['index'] for v in info['variables']], [256, 257, 258, 259])
        self.assertEqual(info['processData'][0]['in']['bitLength'], 24)
        tree = ET.parse(self.xml)
        self.assertEqual(tree.find('.//i:Variable/i:Datatype', NS).get('{http://www.w3.org/2001/XMLSchema-instance}type'), 'UIntegerT')
        self.xml.write_bytes(self.xml.read_bytes().replace(b'Switching sensor', b'Switching SENSOR', 1))
        self.run_cli('validate', self.xml, success=False)

    def test_duplicate_index_and_overlapping_process_bits_rejected(self):
        entry = storage_scalar('0x0100U')
        self.generate_od(f'{entry}, {entry}', ok=False)
        self.assertFalse(self.xml.exists())
        cfg = copy.deepcopy(self.config)
        cfg['processData'][0]['in']['fields'][1]['bitOffset'] = 8
        self.generate(cfg, od=[], ok=False)
        self.assertFalse(self.xml.exists())

    def test_pack_is_reproducible_and_contains_manifest(self):
        self.generate()
        a, b = [Path(self.tmp.name) / n for n in ('a.zip', 'b.zip')]
        self.run_cli('pack', self.xml, '-o', a)
        self.run_cli('pack', self.xml, '-o', b)
        self.assertEqual(a.read_bytes(), b.read_bytes())
        with zipfile.ZipFile(a) as archive:
            self.assertEqual(set(archive.namelist()), {'device.xml', 'manifest.json'})
            self.assertIn('sha256', json.loads(archive.read('manifest.json'))['files'][0])

    def test_dangling_text_reference_rejected_even_with_correct_crc(self):
        self.generate()
        self.xml.write_bytes(self.xml.read_bytes().replace(b'textId="T_DeviceName"', b'textId="T_Missing"', 1))
        subprocess.run(['node', str(ROOT / 'tools/iodd_stamp.mjs'), 'write', str(self.xml)], check=True, capture_output=True)
        self.run_cli('validate', self.xml, success=False)

    def test_pack_rejects_resource_path_traversal(self):
        self.generate()
        # The reference resolves to a real file inside the base directory, so
        # only the plain-filename rule can reject it: '../' segments are refused
        # even when the target exists and stays inside the package root.
        resource = Path(self.tmp.name) / 'logo.png'
        resource.write_bytes(b'\x89PNG\r\n\x1a\n')
        name = 'assets/../logo.png'
        data = self.xml.read_bytes().replace(
            b'<DeviceName ', f'<VendorLogo name="{name}" /><DeviceName '.encode(), 1)
        self.xml.write_bytes(data)
        subprocess.run(['node', str(ROOT / 'tools/iodd_stamp.mjs'), 'write', str(self.xml)], check=True, capture_output=True)
        result = self.run_cli('pack', self.xml, '-o', Path(self.tmp.name) / 'bad.zip', success=False)
        self.assertIn('Resource must be a plain filename', result.stderr)
        self.assertFalse((Path(self.tmp.name) / 'bad.zip').exists())

    def test_generator_keeps_output_on_invalid_input(self):
        self.generate()
        original = self.xml.read_bytes()
        bad = self.write_od(storage_scalar('0x0100U', low='100U', high='10U'))
        self.run_cli('generate', Path(self.tmp.name) / 'config.json', '-o', self.xml, '--od', bad,
                     *od_flags(ROOT / 'include', bad.parent), success=False)
        self.assertEqual(self.xml.read_bytes(), original)

    def test_wrong_datatype_reference_rejected(self):
        self.generate()
        data = self.xml.read_bytes()
        # Byte-level edit keeps the rest of the document intact, and the CRC is
        # restamped below so the rejection can only come from the reference check.
        mutated = re.sub(rb'<Datatype xsi:type="UIntegerT" bitLength="16">.*?</Datatype>',
                         b'<DatatypeRef datatypeId="D_missing" />', data, count=1, flags=re.S)
        self.assertNotEqual(mutated, data, 'no datatype element matched the byte pattern')
        self.xml.write_bytes(mutated)
        subprocess.run(['node', str(ROOT / 'tools/iodd_stamp.mjs'), 'write', str(self.xml)], check=True, capture_output=True)
        verified = subprocess.run(['node', str(ROOT / 'tools/iodd_stamp.mjs'), 'verify', str(self.xml)],
                                  capture_output=True, text=True)
        self.assertEqual(verified.returncode, 0, verified.stdout + verified.stderr)
        result = self.run_cli('validate', self.xml, success=False)
        self.assertIn('Unresolved datatypeId: D_missing', result.stderr)

    def test_example_maps_and_boolean_fields(self):
        for name, device_id, output_bits in [('reference_device',5678,8), ('switching_sensor',5679,0)]:
            self.run_cli(*self.example_args(name))
            info = json.loads(self.run_cli('inspect', self.xml).stdout)
            self.assertEqual(info['deviceId'], device_id)
            self.assertEqual(info['processData'][0]['in']['fields'][0], {'bitOffset':8,'bitLength':16})
            self.assertEqual(info['processData'][0].get('out',{}).get('bitLength',0), output_bits)
            tree = ET.parse(self.xml)
            self.assertEqual(tree.find('.//i:PhysicalLayer',NS).get('mSequenceCapability'), '11')
            if name == 'switching_sensor':
                self.assertEqual([v['defaultValue'] for v in info['variables']], ['5000','200','0',None])

    def test_invalid_test_configs_rejected_before_output(self):
        for test in [{'Config2': {'index': 24, 'testValue': '0x49'}},
                     {'Config1': {'index': 24, 'testValue': ','.join(['0x49'] * 13)}},
                     {'Config3': {'index': 24, 'testValue': '0x49'}},
                     {'Config1': {'index': 24, 'testValue': 'arbitrary'}}]:
            cfg = copy.deepcopy(self.config)
            cfg['testConfig'] = test
            path = Path(self.tmp.name) / 'invalid-tests.json'
            path.write_text(json.dumps(cfg))
            self.run_cli('generate', path, '-o', self.xml, '--od', self.od,
                         *od_flags(ROOT / 'include', self.od.parent), success=False)
            self.assertFalse(self.xml.exists())

    def test_app_tag_indices_accepted(self):
        # 0x0012/0x0013/0x0018 由 IODD 生成器作为标准识别变量单独声明；应用
        # OD 只能声明三个标签 0x0018-0x001A，生成器接受但不重复输出。
        for index in ('0x0018U', '0x0019U', '0x001AU'):
            self.generate_od(storage_scalar(index))

    def test_every_example_generates_validates_and_inspects(self):
        """三个示例都走完整链路：generate → validate → inspect，没有任何 skip。"""
        expected = {'reference_device': (5678, 0), 'switching_sensor': (5679, 4),
                    'conformance_device': (5680, 7)}
        for name, (device_id, variable_count) in expected.items():
            with self.subTest(name):
                self.run_cli(*self.example_args(name))
                validated = self.run_cli('validate', self.xml)
                self.assertIn('PASS', validated.stdout)
                info = json.loads(self.run_cli('inspect', self.xml).stdout)
                self.assertEqual(info['deviceId'], device_id)
                self.assertEqual(len(info['variables']), variable_count)
                self.assertEqual(info['checker']['name'], 'iolinki-iodd-cli')

    def test_generated_business_rule_requirements(self):
        for name, value in [('reference_device', '0x00'), ('switching_sensor', '0x13,0x88')]:
            self.run_cli(*self.example_args(name))
            tree = ET.parse(self.xml)
            refs = {n.get('id') for n in tree.findall('.//i:StdVariableRef', NS)}
            self.assertTrue({'V_DirectParameters_2', 'V_ProductName', 'V_ApplicationSpecificTag'} <= refs)
            self.assertEqual(tree.find('.//i:Config1', NS).attrib, {'index': '24', 'testValue': '0x49'})
            self.assertEqual(tree.find('.//i:Config2', NS).attrib, {'index': '256', 'testValue': value})
            self.assertEqual(len(tree.find('.//i:Config3', NS).get('testValue').split(',')), 13)
            if name == 'switching_sensor':
                dt = tree.find('.//i:Variable[@id="V_OD_0103"]/i:Datatype', NS)
                self.assertIsNone(dt.find('i:ValueRange', NS))
                self.assertEqual(dt.find('i:SingleValue', NS).get('value'), '1')

    def test_release_packages_use_canonical_names_and_exact_sources(self):
        subprocess.run([sys.executable, str(ROOT / 'tools/package_release_iodds.py'), self.tmp.name, '2.1.1'], check=True)
        for example, name in [('reference_device', 'counter'), ('switching_sensor', 'switching-sensor')]:
            with zipfile.ZipFile(Path(self.tmp.name) / f'iolinki-2.1.1-{name}-IODD.zip') as archive:
                filename = f'iolinki-{name}-20261002-IODD1.1.xml'
                self.assertEqual(set(archive.namelist()), {filename, 'manifest.json'})
                self.assertEqual(archive.read(filename), (ROOT / 'examples' / example / 'device.xml').read_bytes())
                if os.environ.get('IODD_CHECKER'):
                    staged = Path(self.tmp.name) / filename
                    staged.write_bytes(archive.read(filename))
                    result = subprocess.run([os.environ['IODD_CHECKER'], str(staged)], capture_output=True, text=True, timeout=45)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(os.environ.get('IODD_CHECKER'), 'set IODD_CHECKER to an operator-owned genuine Checker wrapper')
    def test_genuine_checker_accepts_examples_and_rejects_missing_ref(self):
        checker = os.environ['IODD_CHECKER']
        for example in ('reference_device', 'switching_sensor'):
            filename = Path(self.tmp.name) / f'iolinki-{example}-20261002-IODD1.1.xml'
            self.run_cli(*self.example_args(example, filename))
            positive = subprocess.run([checker, str(filename)], capture_output=True, text=True, timeout=45)
            self.assertEqual(positive.returncode, 0, positive.stdout + positive.stderr)
            filename.write_bytes(filename.read_bytes().replace(b'        <StdVariableRef id="V_ProductName" />\n', b''))
            subprocess.run(['node', str(ROOT / 'tools/iodd_stamp.mjs'), 'write', str(filename)], check=True, capture_output=True)
            negative = subprocess.run([checker, str(filename)], capture_output=True, text=True, timeout=45)
            self.assertNotEqual(negative.returncode, 0)
            self.assertIn('V_ProductName is missing', negative.stdout + negative.stderr)

    def test_shipped_xml_matches_configuration(self):
        for name, stem in (('reference_device', 'device'), ('switching_sensor', 'device'),
                           ('conformance_device', 'device')):
            base = ROOT / 'examples' / name
            self.run_cli(*self.example_args(name, self.xml))
            self.assertEqual(self.xml.read_bytes(), (base / (stem + '.xml')).read_bytes(), name)

    # 让 HANDLER 用例能编译的最小后端；提取只看指针是否为常量 NULL。
    HANDLER_STUBS = (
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
        'static void stub_change(iolink_app_t* self, const iolink_od_entry_t* entry,\n'
        '                        const uint8_t* data, size_t len)\n'
        '{\n'
        '    (void) self;\n'
        '    (void) entry;\n'
        '    (void) data;\n'
        '    (void) len;\n'
        '}\n'
        'static uint8_t g_tag[8];\n'
        'static uint8_t g_tag_len;\n')

    def test_invalid_od_entries_rejected(self):
        """非法表项必须显式失败，并给出能区分原因的错误，而不是笼统的退出码。"""
        # 头文件编译断言触发的拒绝：必须看到断言本身，避免把缺失的 include
        # 或别处的编译错误当成规则命中。
        assert_hit = ('parsing the C object dictionary failed', 'iolink_od_check_')
        handler = (f'IOLINK_OD_HANDLER_SCALAR(0x0100U, IOLINK_OD_DT_U8, 0U, '
                   f'IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "T", '
                   f'stub_read, stub_write, NULL, NULL)')
        cases = {
            # 常量范围/默认值越界与保留区索引由头文件断言在编译期拒绝。
            'range': (storage_scalar('0x0100U', low='100U', high='10U'), assert_hit),
            'default': (storage_scalar('0x0100U', default='70000U'), assert_hit),
            'reserved-index': (storage_scalar('0x0004U'), assert_hit),
            # 可写字节串必须给出协议长度上限。
            'bytes-block': ('IOLINK_OD_STORAGE_BYTES(0x0100U, g_tag, sizeof(g_tag), &g_tag_len, '
                            'IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE, '
                            'IOLINK_OD_STORAGE_VOLATILE, 0U, "T", NULL, NULL)', assert_hit),
            # 无方向 HANDLER 能编译，但不可能被读写，导出必须显式失败。
            'handler-direction': (handler.replace('stub_read, stub_write,', 'NULL, NULL,'),
                                  ('no access direction',)),
            # TRIGGER 的动作是 on_change：declare 一个永不执行的 write 后端是矛盾描述。
            'trigger-write': (handler.replace('IOLINK_OD_WRITE_VOLATILE',
                                              'IOLINK_OD_WRITE_TRIGGER'),
                              ('TRIGGER entry declares a write callback',)),
            # 可读但没有动作的 TRIGGER 也无法触发：与 init 的 TRIGGER 动作检查一致。
            'trigger-no-action': (handler.replace('IOLINK_OD_WRITE_VOLATILE',
                                                  'IOLINK_OD_WRITE_TRIGGER')
                                  .replace('stub_read, stub_write,', 'stub_read, NULL,'),
                                  ('TRIGGER entry has no on_change action',)),
        }
        for label, (entry, reasons) in cases.items():
            with self.subTest(label):
                result = self.generate_od(entry, ok=False, extra=self.HANDLER_STUBS)
                for reason in reasons:
                    self.assertIn(reason, result.stderr, label)
                self.assertFalse(self.xml.exists(), label)
        cfg = copy.deepcopy(self.config)
        cfg['processData'][0]['in']['fields'][0]['datatype'] = 'UnknownT'
        self.generate(cfg, ok=False)
        self.assertFalse(self.xml.exists())

    def test_export_datatypes_match_the_c_description(self):
        """U8/U16/U32/BOOL/bytes 与 HANDLER 的 datatype、长度、权限和默认值。"""
        entries = ', '.join([
            storage_scalar('0x0200U', ptr='g_value', low='0U', high='1000U', default='7U',
                           name='Counter'),
            storage_scalar('0x0201U', ptr='g_word', access='IOLINK_OD_ACCESS_READ',
                           low='0U', high='0xFFFFU', default='1U', name='Serial'),
            storage_scalar('0x0202U', ptr='g_flag', access='IOLINK_OD_ACCESS_WRITE',
                           low='0U', high='0xFFU', default='0U', name='Command'),
            ('IOLINK_OD_STORAGE_BOOL(0x0203U, &g_flag, IOLINK_OD_ACCESS_RW, '
             'IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 1U, "Enabled", '
             'NULL, NULL)'),
            ('IOLINK_OD_STORAGE_BYTES(0x0204U, g_tag, sizeof(g_tag), &g_tag_len, '
             'IOLINK_OD_ACCESS_RW, IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 4U, '
             '"Tag", NULL, NULL)'),
            ('IOLINK_OD_HANDLER_SCALAR(0x0205U, IOLINK_OD_DT_U16, IOLINK_OD_ACCESS_LOCK_PARAM, '
             'IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE, 0U, 100U, 9U, "Handler", '
             'stub_read, stub_write, NULL, NULL)'),
            ('IOLINK_OD_HANDLER_SCALAR(0x0206U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE, '
             'IOLINK_OD_STORAGE_VOLATILE, 0U, 0xFFU, 0U, "ReadOnly", stub_read, NULL, NULL, NULL)'),
            ('IOLINK_OD_HANDLER_BYTES(0x0207U, 0U, IOLINK_OD_WRITE_VOLATILE, '
             'IOLINK_OD_STORAGE_VOLATILE, 6U, "Block", NULL, stub_write, NULL, NULL)'),
            # TRIGGER + read：可读的动作对象；动作本身给写方向。
            ('IOLINK_OD_HANDLER_SCALAR(0x0208U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_TRIGGER, '
             'IOLINK_OD_STORAGE_VOLATILE, 1U, 1U, 0U, "Teach", stub_read, NULL, NULL, '
             'stub_change)'),
            # 只有动作的 TRIGGER：只写。
            ('IOLINK_OD_HANDLER_SCALAR(0x0209U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_TRIGGER, '
             'IOLINK_OD_STORAGE_VOLATILE, 1U, 1U, 0U, "Reset", NULL, NULL, NULL, stub_change)'),
        ])
        variables = {v['index']: v
                     for v in self.od_variables(self.write_od(entries, extra=self.HANDLER_STUBS))}
        expected = {
            0x0200: ('UIntegerT', 16, 'rw', 7, 0, 1000),
            0x0201: ('UIntegerT', 32, 'ro', 1, 0, 0xFFFF),
            0x0202: ('UIntegerT', 8, 'wo', 0, 0, 0xFF),
            0x0203: ('BooleanT', 1, 'rw', 1, 0, 1),
            0x0204: ('OctetStringT', 32, 'rw', None, None, None),
            0x0205: ('UIntegerT', 16, 'rw', 9, 0, 100),
            0x0206: ('UIntegerT', 8, 'ro', 0, 0, 0xFF),
            0x0207: ('OctetStringT', 48, 'wo', None, None, None),
            0x0208: ('UIntegerT', 8, 'rw', None, 1, 1),
            0x0209: ('UIntegerT', 8, 'wo', None, 1, 1),
        }
        self.assertEqual(sorted(variables), sorted(expected))
        for index, (datatype, bits, rights, default, low, high) in expected.items():
            variable = variables[index]
            self.assertEqual((variable['datatype'], variable['bitLength'], variable['accessRights']),
                             (datatype, bits, rights), hex(index))
            self.assertEqual(variable.get('defaultValue'), default, hex(index))
            self.assertEqual(variable.get('lowerValue'), low, hex(index))
            self.assertEqual(variable.get('upperValue'), high, hex(index))

    def test_extraction_follows_the_compiler_semantics(self):
        """typedef、头文件对象、成员指针、宏别名与 #if 都按给定编译配置解析。"""
        base = Path(self.tmp.name)
        (base / 'app_types.h').write_text(
            'typedef uint16_t app_word_t;\n'
            'typedef struct\n'
            '{\n'
            '    uint8_t enabled;\n'
            '    uint32_t counter;\n'
            '} app_state_t;\n'
            'extern app_word_t g_header_word;\n'
            'extern app_state_t g_state;\n'
            '#define APP_IDX_WORD 0x0200U\n'
            '#define APP_NAME_WORD "Header word"\n'
            '#define APP_NO_WRITE ((iolink_od_write_fn) NULL)\n')
        source = base / 'od.c'
        source.write_text(
            '#include "iolinki/od.h"\n'
            '#include "app_types.h"\n'
            'app_word_t g_header_word;\n'
            'app_state_t g_state;\n'
            'static uint8_t g_extra;\n'
            'static iolink_result_t stub_read(iolink_app_t* self, const iolink_od_entry_t* entry,\n'
            '                                 uint8_t* out, size_t cap)\n'
            '{\n'
            '    (void) self;\n'
            '    (void) entry;\n'
            '    (void) out;\n'
            '    (void) cap;\n'
            '    return iolink_result_error(IOLINK_RESULT_NOT_HANDLED);\n'
            '}\n'
            'static const iolink_od_entry_t t[] = {\n'
            '    IOLINK_OD_STORAGE_SCALAR(APP_IDX_WORD, &g_header_word, IOLINK_OD_ACCESS_RW,\n'
            '                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE,\n'
            '                             0U, 0xFFFFU, 0U, APP_NAME_WORD, NULL, NULL),\n'
            '    IOLINK_OD_STORAGE_SCALAR(0x0201U, &g_state.counter, IOLINK_OD_ACCESS_READ,\n'
            '                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE,\n'
            '                             0U, 0xFFFFFFFFU, 0U, "Counter", NULL, NULL),\n'
            '    IOLINK_OD_HANDLER_SCALAR(0x0203U, IOLINK_OD_DT_U8, 0U, IOLINK_OD_WRITE_VOLATILE,\n'
            '                             IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, "Read only",\n'
            '                             stub_read, APP_NO_WRITE, NULL, NULL),\n'
            '#if defined(APP_EXTRA_PARAMETER)\n'
            '    IOLINK_OD_STORAGE_SCALAR(0x0202U, &g_extra, IOLINK_OD_ACCESS_RW,\n'
            '                             IOLINK_OD_WRITE_VOLATILE, IOLINK_OD_STORAGE_VOLATILE,\n'
            '                             0U, 0xFFU, 0U, "Extra", NULL, NULL),\n'
            '#endif\n'
            '};\n')
        variables = {v['index']: v for v in self.od_variables(source, base,
                                                             defines=['APP_EXTRA_PARAMETER'])}
        self.assertEqual(sorted(variables), [0x0200, 0x0201, 0x0202, 0x0203])
        self.assertEqual(variables[0x0200]['name'], 'Header word')
        self.assertEqual(variables[0x0200]['bitLength'], 16)  # typedef 的宽度
        self.assertEqual(variables[0x0201]['bitLength'], 32)  # 结构体成员指针
        self.assertEqual(variables[0x0201]['accessRights'], 'ro')
        # 强制转换的 NULL 别名仍然是"没有写后端"，不会被当成非空回调。
        self.assertEqual(variables[0x0203]['accessRights'], 'ro')
        without_define = {v['index'] for v in self.od_variables(source, base)}
        self.assertEqual(without_define, {0x0200, 0x0201, 0x0203})

    def test_extraction_requires_an_explicit_compiler_configuration(self):
        """没有 --cc/--target 时不得猜测宿主 ABI；JSON-only 仍然不需要编译配置。"""
        source = self.write_od(storage_scalar('0x0100U'))
        config = Path(self.tmp.name) / 'config.json'
        config.write_text(json.dumps(self.config))
        result = self.run_cli('generate', config, '-o', self.xml, '--od', source, success=False)
        self.assertIn('--cc and --target are required with --od', result.stderr)
        self.assertFalse(self.xml.exists())
        result = self.run_cli('generate', config, '-o', self.xml, '--cc', CC, success=False)
        self.assertIn('--cc is only meaningful together with --od', result.stderr)
        self.assertFalse(self.xml.exists())

    def test_extraction_rejects_tables_and_indexes_it_cannot_resolve(self):
        """读不出编译器语义的表与被两个源覆盖的索引都必须显式失败。"""
        base = Path(self.tmp.name)
        # 运行期才填内容的表没有可读的常量初始化器，不能当作元数据。
        mutable = base / 'mutable.c'
        mutable.write_text('#include "iolinki/od.h"\nstatic iolink_od_entry_t t[1];\n')
        with self.assertRaises(iodd_extract.ExtractionError) as caught:
            self.od_variables(mutable)
        self.assertIn('not a constant initializer list', str(caught.exception))
        # 完全没有表：报"没有找到表"，而不是导出空变量集。
        notable = base / 'notable.c'
        notable.write_text('#include "iolinki/od.h"\n')
        with self.assertRaises(iodd_extract.ExtractionError) as caught:
            self.od_variables(notable)
        self.assertIn('no `const iolink_od_entry_t[...]` table found', str(caught.exception))
        empty = base / 'empty.c'
        empty.write_text('#include "iolinki/od.h"\nstatic const iolink_od_entry_t t[] = {};\n')
        with self.assertRaises(iodd_extract.ExtractionError) as caught:
            self.od_variables(empty)
        self.assertIn('has no entries', str(caught.exception))
        first = self.write_od(storage_scalar('0x0100U'), name='first.c')
        second = self.write_od(storage_scalar('0x0100U', name='Other'), name='second.c')
        config = Path(self.tmp.name) / 'config.json'
        config.write_text(json.dumps(self.config))
        result = self.run_cli('generate', config, '-o', self.xml, '--od', first, '--od', second,
                              *od_flags(ROOT / 'include', base), success=False)
        self.assertIn('duplicate OD variable indexes across sources', result.stderr)
        self.assertFalse(self.xml.exists())

    def test_invalid_document_metadata_rejected(self):
        for key, value in [('releaseDate','tomorrow'), ('version','1'), ('vendorId',True),
                           ('variables', [])]:
            cfg = copy.deepcopy(self.config)
            cfg[key] = value
            path = Path(self.tmp.name) / 'bad.json'
            path.write_text(json.dumps(cfg))
            self.run_cli('generate', path, '-o', self.xml, '--od', self.od,
                         *od_flags(ROOT / 'include', self.od.parent), success=False)

    def test_sensor_c_wire_data_and_parameter_services_match_iodd(self):
        """Decode bytes from the actual application C implementation using IODD offsets."""
        library = Path(self.tmp.name) / 'sensor.so'
        shim = Path(self.tmp.name) / 'sensor_shim.c'
        # 测试只链接示例的 OD 应用；垫片把它接到真实的设备级 OD 入口。
        shim.write_text(r"""
#include "switching_sensor.h"
#include "iolinki/device.h"
#include "iolinki/od.h"
#include "iolinki/port.h"
#include <stddef.h>
#include <string.h>

/* 设备上下文只保存配置指针，因此这里引用的每个对象都必须覆盖整个使用期：
 * 配置、栈参数、应用 trait、身份、OD 表与实例单元全部是文件作用域。 */
static switching_sensor_t g_sensor;
static iolink_od_app_t g_app;
static iolink_device_ctx_t g_device;
static iolink_device_config_t g_config;
static iolink_device_app_t g_app_trait;
static uint64_t g_time_us;

static uint64_t shim_time_us(iolink_app_t* self) { (void) self; return g_time_us; }
static int shim_phy_init(iolink_app_t* self) { (void) self; return 0; }
static void shim_phy_set_mode(iolink_app_t* self, iolink_phy_mode_t mode)
{
    (void) self;
    (void) mode;
}

static const iolink_phy_api_t k_phy = {.init = shim_phy_init, .set_mode = shim_phy_set_mode};
static const iolink_stack_config_t k_stack = {
    .m_seq_type = IOLINK_M_SEQ_TYPE_2_V, .od_width = 1U, .pd_in_len = 0U, .pd_out_len = 0U};
static const iolink_device_info_t k_info = {
    .vendor_name = "iolinki", .vendor_text = "iolinki", .product_name = "Switching sensor",
    .product_id = "switching-sensor", .product_text = "Switching sensor",
    .serial_number = "0", .hardware_revision = "0", .firmware_revision = "0",
    .vendor_id = 1234U, .device_id = 5679U, .min_cycle_time = 100U,
    .revision_id = IOLINK_REVISION_ID_1_1, .device_status = 0U, .access_locks = 0U};

/* 真实移植的临界区：覆盖 src/platform.c 的弱默认实现，否则 init 拒绝启动。 */
iolink_critical_state_t iolink_critical_enter(void) { return (iolink_critical_state_t) 0; }
void iolink_critical_exit(iolink_critical_state_t state) { (void) state; }

int shim_init(void)
{
    switching_sensor_init(&g_sensor);
    switching_sensor_od_init(&g_app);
    g_app_trait.self = (iolink_app_t*) &g_sensor;
    g_app_trait.time_us = shim_time_us;
    (void) memset(&g_config, 0, sizeof g_config);
    g_config.phy = &k_phy;
    g_config.stack = &k_stack;
    g_config.app = &g_app_trait;
    g_config.device_info = &k_info;
    g_config.od = &g_app;
    return iolink_device_init(&g_device, &g_config);
}

const unsigned char* shim_pd(void) { return g_sensor.pd; }
int shim_sample(unsigned value, int valid)
{
    return switching_sensor_sample(&g_sensor, (unsigned short) value, valid != 0) ? 1 : 0;
}
unsigned shim_threshold(void) { return (unsigned) g_sensor.threshold; }

int shim_read(unsigned index, unsigned sub, unsigned char* out, size_t cap, size_t* len)
{
    const iolink_result_t r = iolink_device_od_read(&g_device, (uint16_t) index, (uint8_t) sub,
                                                    out, cap);
    *len = (size_t) r.len;
    return r.code;
}

int shim_write(unsigned index, unsigned sub, const unsigned char* data, size_t len)
{
    return iolink_device_od_write(&g_device, (uint16_t) index, (uint8_t) sub, data, len).code;
}
""")
        subprocess.run(['cc', '-shared', '-fPIC', '-std=c99', '-Wall', '-Werror',
                        '-I' + str(ROOT / 'include'),
                        '-I' + str(ROOT / 'examples/switching_sensor'),
                        str(ROOT / 'examples/switching_sensor/switching_sensor.c'),
                        str(ROOT / 'examples/switching_sensor/switching_sensor_od.c'),
                        *sorted(str(path) for path in (ROOT / 'src').glob('*.c')),
                        str(shim), '-o', str(library)], check=True)
        lib = ctypes.CDLL(str(library))
        lib.shim_sample.argtypes = [ctypes.c_uint, ctypes.c_int]
        lib.shim_sample.restype = ctypes.c_int
        lib.shim_read.argtypes = [ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
        lib.shim_read.restype = ctypes.c_int
        lib.shim_write.argtypes = [ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p, ctypes.c_size_t]
        lib.shim_write.restype = ctypes.c_int
        lib.shim_threshold.restype = ctypes.c_uint
        lib.shim_pd.restype = ctypes.POINTER(ctypes.c_uint8 * 3)
        self.assertEqual(lib.shim_init(), 0)
        self.generate()
        info = json.loads(self.run_cli('inspect', self.xml).stdout)
        for sample, valid in [(5100, True), (4900, True), (4800, True), (12345, False)]:
            output = lib.shim_sample(sample, 1 if valid else 0)
            wire = int.from_bytes(bytes(lib.shim_pd().contents), 'big')
            fields = info['processData'][0]['in']['fields']
            values = [(wire >> f['bitOffset']) & ((1 << f['bitLength']) - 1) for f in fields]
            self.assertEqual(values, [sample, int(valid), int(output)])
        table = {v['index']: v['bitLength'] for v in self.od_variables(self.od)}
        for variable in info['variables']:
            index = variable['index']
            if variable['accessRights'] != 'wo':
                data = (ctypes.c_uint8 * 8)()
                length = ctypes.c_size_t(8)
                error = lib.shim_read(index, 0, data, 8, ctypes.byref(length))
                self.assertEqual(error, 0)
                self.assertEqual(length.value, table[index] // 8)
                self.assertEqual(int.from_bytes(bytes(data[:length.value]), 'big'),
                                 int(variable['defaultValue']))
        lib.shim_sample(5432, 1)
        teach = (ctypes.c_uint8 * 1)(1)
        self.assertEqual(lib.shim_write(259, 0, teach, 1), 0)
        self.assertEqual(lib.shim_threshold(), 5432)
        self.assertNotEqual(lib.shim_write(259, 1, teach, 1), 0)

    def test_boolean_xml_uses_the_boolean_schema_shape(self):
        od = self.write_od(
            'IOLINK_OD_STORAGE_BOOL(0x0203U, &g_flag, IOLINK_OD_ACCESS_RW, '
            'IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, '
            '"Enabled", NULL, NULL)')
        self.generate(od=[od])
        variable = ET.parse(self.xml).getroot().find('.//i:Variable[@index="515"]', NS)
        self.assertIsNotNone(variable)
        datatype = variable.find('i:Datatype', NS)
        self.assertEqual(datatype.attrib,
                         {'{http://www.w3.org/2001/XMLSchema-instance}type': 'BooleanT'})
        self.assertEqual(list(datatype), [])
        self.assertIsNotNone(variable.find('i:Name', NS))
        self.run_cli('validate', self.xml)

    @unittest.skipUnless(os.environ.get('IODD_SCHEMA'), 'set IODD_SCHEMA to an externally obtained official IODD1.1.xsd')
    def test_boolean_variable_validates_against_official_schema(self):
        od = self.write_od(
            'IOLINK_OD_STORAGE_BOOL(0x0203U, &g_flag, IOLINK_OD_ACCESS_RW, '
            'IOLINK_OD_WRITE_STORE, IOLINK_OD_STORAGE_VOLATILE, 0U, 1U, 0U, '
            '"Enabled", NULL, NULL)')
        self.generate(od=[od])
        self.run_cli('validate', self.xml, '--schema', os.environ['IODD_SCHEMA'])

    @unittest.skipUnless(os.environ.get('IODD_SCHEMA'), 'set IODD_SCHEMA to an externally obtained official IODD1.1.xsd')
    def test_examples_validate_against_official_schema(self):
        for name, stem in (('reference_device', 'device'), ('switching_sensor', 'device'),
                           ('conformance_device', 'device')):
            self.run_cli(*self.example_args(name))
            self.run_cli('validate', self.xml, '--schema', os.environ['IODD_SCHEMA'])

if __name__ == '__main__':
    unittest.main()
