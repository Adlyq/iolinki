#!/usr/bin/env python3
"""从 C 对象字典表提取 IODD 变量描述。

C 表是参数元数据的唯一事实源。提取只使用编译器给出的语义：Clang AST 提供
表变量、元素划分与字段布局，编译器常量折叠提供字段值与名称字符。两者都来自
同一个按调用方显式编译配置（`--cc`、`--target`、`--cflag`）预处理过的翻译
单元；本模块不读取 `compile_commands.json`，也不把宿主 ABI 当作目标 ABI。

任何无法由编译器确定的值都是显式错误：不做正则解析、不猜类型、不把
"不是字面 NULL" 当作非空、不把表达式文本当作值。
"""
import json
import re
import subprocess
import tempfile
from pathlib import Path

ENTRY_TYPE = 'iolink_od_entry_t'

SCALAR_WIDTHS = {'U8': 8, 'U16': 16, 'U32': 32}
SCALAR_MAXIMUMS = {'U8': 0xFF, 'U16': 0xFFFF, 'U32': 0xFFFFFFFF, 'BOOL': 1}

# 这些名字来自公共头 include/iolinki/od.h；值由编译器求值，不在本文件写死。
DT_CONSTANTS = {
    'IOLINK_OD_DT_U8': 'U8',
    'IOLINK_OD_DT_U16': 'U16',
    'IOLINK_OD_DT_U32': 'U32',
    'IOLINK_OD_DT_BOOL': 'BOOL',
    'IOLINK_OD_DT_OCTET_STRING': 'OCTET_STRING',
}
SEMANTICS_CONSTANTS = {
    'IOLINK_OD_WRITE_STORE': 'STORE',
    'IOLINK_OD_WRITE_VOLATILE': 'VOLATILE',
    'IOLINK_OD_WRITE_TRIGGER': 'TRIGGER',
}
ACCESS_CONSTANTS = {
    'IOLINK_OD_ACCESS_READ': 'READ',
    'IOLINK_OD_ACCESS_WRITE': 'WRITE',
    'IOLINK_OD_ACCESS_LOCK_PARAM': 'LOCK_PARAM',
}
BACKEND_CONSTANTS = {
    'IOLINK_OD_BACKEND_STORAGE': 'STORAGE',
    'IOLINK_OD_BACKEND_HANDLER': 'HANDLER',
}
STORAGE_CONSTANTS = {
    'IOLINK_OD_STORAGE_VOLATILE': 'VOLATILE',
    'IOLINK_OD_STORAGE_DS': 'DS',
}
HANDLER_CONSTANTS = {
    'IOLINK_OD_HANDLER_NONE': 'NONE',
}


class ExtractionError(ValueError):
    """提取失败；消息面向调用方，说明具体原因而不是笼统的失败。"""


class BuildConfig:
    """调用方显式给出的导出编译配置。

    没有默认值可言：编译器路径、目标三元组和每一项 include/define 都由调用方
    传入，本模块不猜，也不从 `compile_commands.json` 里挑一条记录。
    """

    def __init__(self, cc, target, cflags):
        """三项目都必须由调用方给出，`cflags=()` 表示"显式没有额外 flag"。

        `cflags` 没有默认值：省略它和显式传空都不该被混为一谈，因此漏传是
        `TypeError`，显式空元组才是"这套配置不需要 include/define"。
        """
        if not cc:
            raise ExtractionError('a compiler path (--cc) is required to read the C object dictionary')
        if not target:
            raise ExtractionError('a target triple (--target) is required so the host ABI is not '
                                  'assumed for the target')
        self.cc = str(cc)
        self.target = str(target)
        self.cflags = tuple(str(flag) for flag in cflags)


def _run(command, what):
    try:
        result = subprocess.run(command, capture_output=True, text=True)
    except FileNotFoundError as error:
        raise ExtractionError(f'{what}: {command[0]} is not available') from error
    if result.returncode:
        raise ExtractionError(f'{what} failed ({command[0]}): ' + (result.stderr or result.stdout).strip())
    return result.stdout


UTF8_CHARSETS = ('utf-8', 'utf8')


def _require_utf8_exec_charset(config):
    """名称字节按 UTF-8 解码；调用方显式选了别的执行字符集时不能猜。"""
    charset = None
    flags = list(config.cflags)
    for index, flag in enumerate(flags):
        if flag in ('-fexec-charset', '--exec-charset'):
            if index + 1 >= len(flags):
                raise ExtractionError(f'the compilation configuration ends with {flag} but no '
                                      'character set')
            charset = flags[index + 1]
        elif flag.startswith(('-fexec-charset=', '--exec-charset=')):
            charset = flag.split('=', 1)[1]
    if charset is None:
        return
    if charset.replace('_', '-').lower() not in UTF8_CHARSETS:
        raise ExtractionError(
            f'the compilation configuration selects execution character set {charset!r}; IODD '
            'text is UTF-8, and the extractor decodes name bytes as UTF-8 only rather than '
            'guessing another encoding')


def _decl_file(node):
    """声明位置的文件。

    Clang 的 JSON AST 只在位置与主文件不同时才写出 `file`，因此缺失表示
    主文件（也就是被提取的 OD 源）。宏展开优先取 expansionLoc。
    """
    location = node.get('loc') or {}
    for key in ('expansionLoc', 'spellingLoc'):
        if key in location:
            return _decl_file({'loc': location[key]})
    return location.get('file')


def _walk(node):
    yield node
    for child in node.get('inner') or ():
        yield from _walk(child)


class _Ast:
    def __init__(self, tree):
        self.tree = tree
        self.enum_values = {}
        self._varnames = {}

    def entries(self, source):
        """该源文件里定义的 `const iolink_od_entry_t[...]` 表。"""
        found = []
        for node in _walk(self.tree):
            if node.get('kind') != 'VarDecl':
                continue
            qual = (node.get('type') or {}).get('qualType', '')
            if ENTRY_TYPE not in qual or not qual.rstrip().endswith(']'):
                continue
            if _decl_file(node) not in (None, str(source)):
                continue
            found.append(node)
        return found

    def layout(self):
        """`iolink_od_entry` 的字段路径，按编译器给出的声明顺序。

        字段重排（例如把 `block_len` 移到 union 之前）不影响提取；这里从不
        假定字段槽序号。
        """
        for node in _walk(self.tree):
            if node.get('kind') != 'RecordDecl' or node.get('name') != 'iolink_od_entry':
                continue
            if not node.get('completeDefinition'):
                continue
            paths, seen = [], set()
            for path, name in _field_paths(node):
                if name in seen:
                    continue
                seen.add(name)
                paths.append((path, name))
            return paths
        raise ExtractionError(
            f'the compiler did not emit a complete `{ENTRY_TYPE}` record; the OD source does not '
            'reach a definition of the entry type')


def _field_paths(record, prefix=()):
    """把记录布局展开成 (字段路径, 名称) 列表。

    路径直接来自编译器给出的 `FieldDecl`。匿名结构体/联合体没有自己的字段名，
    但它们的成员仍然经由外层具名字段访问，所以遇到无名的完整 `RecordDecl`
    时先记住它，等紧随其后的 `FieldDecl` 声明该类型成员时再下钻——字段重排
    （例如把 `block_len` 移到 union 之前）因此不影响结果，这里从不假定槽序号。
    """
    paths = []
    pending = None
    for child in record.get('inner') or ():
        kind = child.get('kind')
        if kind == 'RecordDecl' and not child.get('name') and child.get('completeDefinition'):
            pending = child
            continue
        if kind != 'FieldDecl':
            continue
        name = child['name']
        qual = (child.get('type') or {}).get('qualType', '')
        anonymous = 'unnamed' in qual or 'anonymous' in qual
        if pending is not None and anonymous:
            paths.extend(_field_paths(pending, prefix + (name,)))
        else:
            paths.append((prefix + (name,), '_'.join(prefix + (name,))))
        pending = None
    return paths


VALUE_FIELDS = ('index', 'subindex', 'max_subindex', 'datatype', 'access', 'write_semantics',
                'storage', 'handler', 'backend', 'block_len', 'capacity', 'range_min',
                'range_max', 'scalar_default')
HANDLER_FIELDS = ('u_handler_read', 'u_handler_write')
STORAGE_POINTER_FIELDS = ('u_storage_value', 'u_storage_str_len')
NULLABLE_FIELDS = ('name', 'validate', 'on_change')


def _accessor(node, path):
    text = f'({node})'
    for step in path:
        text += '.' + step if step else ''
    return text


def _probe_calls(layout, tables):
    """为每个字段生成 (探针名, C 表达式)。

    值字段求值，指针字段求值 NULL/非 NULL——那是编译器对初始化器的判定，
    不是对表达式文本的解释。名称长度同样由编译器折叠，供随后逐字符读取。
    """
    probes = []
    for table_index, table in enumerate(tables):
        prefix = f'iolinki_iodd_probe_{table_index}'
        for element in range(len(table['elements'])):
            entry = f"{table['symbol']}[{element}]"
            for path, name in layout:
                if name in VALUE_FIELDS:
                    probes.append((f'{prefix}_{element}_{name}',
                                   f'(unsigned long long) {_accessor(entry, path)}'))
                elif name in NULLABLE_FIELDS or name in HANDLER_FIELDS or \
                        name in STORAGE_POINTER_FIELDS:
                    probes.append((f'{prefix}_{element}_{name}_null',
                                   f'({_accessor(entry, path)} == 0) ? 1ULL : 0ULL'))
                    if name == 'name':
                        probes.append((f'{prefix}_{element}_name_length',
                                       f'({_accessor(entry, path)} == 0) ? 0ULL : '
                                       f'(unsigned long long) __builtin_strlen('
                                       f'{_accessor(entry, path)})'))
    return probes


CONSTANT_NAMES = list(DT_CONSTANTS) + list(SEMANTICS_CONSTANTS) + list(ACCESS_CONSTANTS) + \
    list(BACKEND_CONSTANTS) + list(STORAGE_CONSTANTS) + list(HANDLER_CONSTANTS)


def _constant_values(config, workdir):
    """求公共头里的常量值。

    表所在的翻译单元已经预处理过，宏定义不再保留；常量因此从同一份
    调用方配置（include/define 相同）直接编译公共头得到，仍由编译器给值。
    """
    lines = ['#include "iolinki/od.h"', '']
    for label in CONSTANT_NAMES:
        lines.append(f'unsigned long long iolinki_iodd_const_{label}(void) '
                     f'{{ return (unsigned long long) ({label}); }}')
    path = workdir / 'constants.c'
    path.write_text('\n'.join(lines) + '\n')
    output = workdir / 'constants.ll'
    command = [config.cc, '-std=c99', '--target=' + config.target, '-w', '-S', '-emit-llvm',
               '-o', str(output), str(path)]
    command[1:1] = list(config.cflags)
    _run(command, 'reading the public OD constants')
    values = _probe_values(output.read_text())
    missing = [name for name in CONSTANT_NAMES if f'iolinki_iodd_const_{name}' not in values]
    if missing:
        raise ExtractionError(
            'the compiler did not expose these public OD constants under the given '
            'configuration: ' + ', '.join(missing[:6]))
    return values


PROBE_HEAD = re.compile(r'^define [^\n]*@(iolinki_[A-Za-z0-9_]+)\([^)]*\)[^\n]*$', re.M)
PROBE_RETURN = re.compile(r'^\s*ret i\d+ (-?\d+)\s*$', re.M)


def _probe_values(text):
    """解析每个探针函数体里的常量 `ret`。

    逐函数切分而不是跨行匹配：未折叠的探针会留下调用和寄存器返回值，跨行
    正则会把下一个函数的 `ret` 算到前一个探针上。
    """
    values = {}
    heads = list(PROBE_HEAD.finditer(text))
    for position, head in enumerate(heads):
        end = heads[position + 1].start() if position + 1 < len(heads) else len(text)
        returned = PROBE_RETURN.search(text, head.end(), end)
        if returned:
            values[head.group(1)] = int(returned.group(1))
    return values


def _preprocess(config, source, workdir):
    """按调用方 flags 预处理一次，作为 AST 与求值的共同输入。"""
    output = workdir / 'od.i'
    command = [config.cc, '-std=c99', '--target=' + config.target, '-E', '-o', str(output),
               str(source)]
    command[1:1] = list(config.cflags)
    _run(command, 'preprocessing the C object dictionary')
    return output


def _ast_tree(config, preprocessed):
    command = [config.cc, '-std=c99', '--target=' + config.target, '-w',
               '-fsyntax-only', '-Xclang', '-ast-dump=json', str(preprocessed)]
    command[1:1] = list(config.cflags)
    try:
        tree = json.loads(_run(command, 'parsing the C object dictionary'))
    except json.JSONDecodeError as error:
        raise ExtractionError('the compiler did not produce a readable AST') from error
    return _Ast(tree)


def _evaluate(config, preprocessed, probes, workdir, label):
    """让编译器在目标 ABI 下折叠每个探针；返回已折叠值和未折叠的探针名。

    输入已经是按调用方 flags 预处理过的固定翻译单元，`-O2` 只作用于这份
    输入，因此不会改变任何 `#if` 或 `__OPTIMIZE__` 的选择。
    """
    lines = [preprocessed.read_text().rstrip('\n')]
    # 每个探针都是外部链接函数：编译器必须保留它，字段值因此以 `ret` 常量出现。
    for name, expression in probes:
        lines.append(f'unsigned long long {name}(void) {{ return {expression}; }}')
    path = workdir / f'{label}.i'
    path.write_text('\n'.join(lines) + '\n')
    output = workdir / f'{label}.ll'
    command = [config.cc, '-std=c99', '--target=' + config.target, '-O2', '-w', '-S',
               '-emit-llvm', '-o', str(output), str(path)]
    command[1:1] = list(config.cflags)
    _run(command, 'probing the C object dictionary')
    text = output.read_text()
    values = _probe_values(text)
    missing = [name for name, _ in probes if name not in values]
    return values, missing


def _require_probes(values, missing, tables, source):
    """未折叠的探针都是显式失败；名称长度的失败单独说明原因。"""
    if not missing:
        return
    lengths = [probe for probe in missing if probe.endswith('_name_length')]
    others = [probe for probe in missing if not probe.endswith('_name_length')]
    if others:
        raise ExtractionError(
            'the compiler did not treat these entry fields as compile-time constants under the '
            'given configuration: ' + ', '.join(others[:6]) + (' ...' if len(others) > 6 else ''))
    for probe in lengths:
        match = re.fullmatch(r'iolinki_iodd_probe_(\d+)_(\d+)_name_length', probe)
        table_index, element = int(match.group(1)), int(match.group(2))
        where = f"{source}: {tables[table_index]['symbol']}[{element}]"
        if values.get(f'iolinki_iodd_probe_{table_index}_{element}_name_null'):
            raise ExtractionError(f'{where}: the entry name is NULL; an IODD variable needs a text')
        raise ExtractionError(
            f'{where}: the entry name is not a compile-time string; the compiler did not fold its '
            'length, so a runtime buffer cannot be exported')


def _constants(values):
    """把编译器求出的枚举值映射回名称；access 保留 `{名称: 值}` 供位运算使用。"""

    def lookup(label):
        return values['iolinki_iodd_const_' + label]

    datatypes = {lookup(name): label for name, label in DT_CONSTANTS.items()}
    semantics = {lookup(name): label for name, label in SEMANTICS_CONSTANTS.items()}
    access = {name[len('IOLINK_OD_ACCESS_'):]: lookup(name) for name in ACCESS_CONSTANTS}
    backends = {lookup(name): label for name, label in BACKEND_CONSTANTS.items()}
    storages = {lookup(name): label for name, label in STORAGE_CONSTANTS.items()}
    return datatypes, semantics, access, backends, storages


def _access_rights(mask, access, where):
    read, write = access['READ'], access['WRITE']
    if mask & read and mask & write:
        return 'rw'
    if mask & read:
        return 'ro'
    if mask & write:
        return 'wo'
    raise ExtractionError(
        f'{where}: the entry has no access direction, so it can never be read or written; '
        'give it a read callback, a write callback or a TRIGGER action')


def _storage_mask(mask, access, where):
    """STORAGE 的完整权限掩码：只有 1/2/3/6/7 合法（与初始化自检一致）。"""
    known = access['READ'] | access['WRITE'] | access['LOCK_PARAM']
    if mask & ~known:
        raise ExtractionError(
            f'{where}: STORAGE access 0x{mask:02X} sets bits outside READ, WRITE and LOCK_PARAM; '
            'the field holds the full permission mask (RO, WO, RW, WO_LOCKED or RW_LOCKED)')
    if (mask & access['LOCK_PARAM']) and not (mask & access['WRITE']):
        raise ExtractionError(
            f'{where}: STORAGE access 0x{mask:02X} sets LOCK_PARAM without WRITE; the Parameter '
            'lock protects write access, so a read-only lock is a dead attribute')
    return mask


def _handler_mask(policy, values, prefix, access, write_semantics, where):
    """HANDLER 的 access 只承载锁策略；方向由 callbacks（TRIGGER 由动作）推导。"""
    if policy & ~access['LOCK_PARAM']:
        raise ExtractionError(
            f'{where}: HANDLER access 0x{policy:02X} is not the Parameter lock policy; only 0 or '
            'LOCK_PARAM belongs there, the direction comes from the callbacks')
    mask = policy & access['LOCK_PARAM']
    if not values[prefix + '_u_handler_read_null']:
        mask |= access['READ']
    if write_semantics == 'TRIGGER':
        if not values[prefix + '_u_handler_write_null']:
            raise ExtractionError(
                f'{where}: a TRIGGER entry declares a write callback; the action is '
                'on_change, so that write backend would never run')
        if values[prefix + '_on_change_null']:
            raise ExtractionError(
                f'{where}: a TRIGGER entry has no on_change action, so it could never '
                'be triggered (the write direction is derived from on_change)')
        mask |= access['WRITE']
    elif not values[prefix + '_u_handler_write_null']:
        mask |= access['WRITE']
    return mask


def _name_probes(tables, lengths):
    probes = []
    for table_index, table in enumerate(tables):
        for element in range(len(table['elements'])):
            for offset in range(lengths[(table_index, element)]):
                probes.append((f'iolinki_iodd_name_{table_index}_{element}_{offset}',
                               f'(unsigned long long) (unsigned char) '
                               f'({table["symbol"]}[{element}].name[{offset}])'))
    return probes


def _names(config, preprocessed, tables, lengths, workdir, source):
    """读取 name 字段指向的字符串内容。

    只按编译器折叠出的字符取值：字面量、`+` 偏移、const 数组、宏别名与常量
    条件选择都落在同一份预处理结果里；运行期才确定的缓冲无法折叠，显式失败。
    字节按 UTF-8 解码（IODD 文本契约），非法字节显式失败而不是替换。
    """
    names = {}
    for table_index, table in enumerate(tables):
        for element in range(len(table['elements'])):
            names[(table_index, element)] = ''
    probes = _name_probes(tables, lengths)
    if not probes:
        return names
    values, missing = _evaluate(config, preprocessed, probes, workdir, 'names')
    if missing:
        match = re.fullmatch(r'iolinki_iodd_name_(\d+)_(\d+)_(\d+)', missing[0])
        table_index, element, offset = (int(match.group(1)), int(match.group(2)),
                                        int(match.group(3)))
        where = f"{source}: {tables[table_index]['symbol']}[{element}]"
        raise ExtractionError(
            f'{where}: the entry name is not a compile-time string; the compiler did not fold '
            f'name[{offset}], so a runtime buffer cannot be exported')
    for table_index, table in enumerate(tables):
        for element in range(len(table['elements'])):
            length = lengths[(table_index, element)]
            raw = bytes(values[f'iolinki_iodd_name_{table_index}_{element}_{offset}']
                        for offset in range(length))
            try:
                names[(table_index, element)] = raw.decode('utf-8')
            except UnicodeDecodeError as error:
                where = f"{source}: {tables[table_index]['symbol']}[{element}]"
                raise ExtractionError(
                    f'{where}: the entry name is not valid UTF-8 (byte {error.start}: '
                    f'{error.reason}); IODD text must be UTF-8') from error
    return names


def _variable(index, name, kind, bit_length, access_rights, lower=None, upper=None):
    variable = {
        'id': f'V_OD_{index:04X}',
        'index': index,
        'name': name,
        'datatype': {'U8': 'UIntegerT', 'U16': 'UIntegerT', 'U32': 'UIntegerT',
                     'BOOL': 'BooleanT', 'OCTET_STRING': 'OctetStringT'}[kind],
        'bitLength': bit_length,
        'accessRights': access_rights,
    }
    # 字节串没有值域：不写这对键，否则生成器会把缺失当成 None 值域。
    if lower is not None and upper is not None:
        variable['lowerValue'] = lower
        variable['upperValue'] = upper
    return variable


def _range_bounds(values, prefix, kind, where):
    low, high = values[prefix + '_range_min'], values[prefix + '_range_max']
    if low > high:
        raise ExtractionError(f'{where}: lower bound {low} exceeds upper bound {high}')
    maximum = SCALAR_MAXIMUMS[kind]
    if high > maximum:
        raise ExtractionError(f'{where}: upper bound {high} exceeds the {kind} maximum {maximum}')
    return low, high


def _apply_default(variable, kind, default, semantics, where):
    """标量默认值：非 TRIGGER 项必须落在合法值域，TRIGGER 项不参与值存储。

    默认值是表项自己的字段，STORAGE 与 HANDLER 标量都携带它（HANDLER 的默认
    值由应用复位钩子落地），因此这里不按 backend 区分。字节串没有默认内容
    模型（`block_default` 不在 IODD 导出范围）。`src/od.c` 的同名规则是
    `IOLINK_OD_DETAIL_DEFAULT_IN_RANGE_OK`。
    """
    if kind == 'OCTET_STRING':
        return
    low, high = variable['lowerValue'], variable['upperValue']
    if low <= default <= high:
        variable['defaultValue'] = default
    elif semantics != 'TRIGGER':
        raise ExtractionError(f'{where}: default value {default} outside [{low}, {high}]')


def _tables(ast, source):
    declarations = ast.entries(source)
    if not declarations:
        raise ExtractionError(
            f'{source}: no `const {ENTRY_TYPE}[...]` table found under the given configuration')
    tables = []
    for node in declarations:
        symbol = node['name']
        inits = [child for child in node.get('inner') or () if child.get('kind') == 'InitListExpr']
        if len(inits) != 1:
            raise ExtractionError(f'{source}: table {symbol} is not a constant initializer list')
        elements = [child for child in inits[0].get('inner') or ()
                    if child.get('kind') == 'InitListExpr']
        if not elements:
            raise ExtractionError(f'{source}: table {symbol} has no entries')
        tables.append({'symbol': symbol, 'elements': elements})
    return tables


def extract(source, config):
    """读取一个 OD 源的 `const iolink_od_entry_t[]` 表，返回 IODD 变量描述。

    输出只由编译器给出的值构成：字段名来自真实的 `FieldDecl` 布局，字段值来自
    编译器在目标 ABI 下的常量折叠，名称内容来自对 `name` 字段的逐字符折叠。
    任何一步无法确定都是异常，不是默认值。
    """
    source = Path(source).resolve()
    if not source.is_file():
        raise ExtractionError(f'OD source not found: {source}')
    _require_utf8_exec_charset(config)
    with tempfile.TemporaryDirectory(prefix='iolinki-iodd-') as temporary:
        workdir = Path(temporary)
        preprocessed = _preprocess(config, source, workdir)
        ast = _ast_tree(config, preprocessed)
        layout = ast.layout()
        tables = _tables(ast, source)
        values, missing = _evaluate(config, preprocessed, _probe_calls(layout, tables),
                                    workdir, 'values')
        _require_probes(values, missing, tables, source)
        values.update(_constant_values(config, workdir))
        datatypes, semantics, access, backends, storages = _constants(values)
        entries, lengths, seen = [], {}, set()
        handler_none = values['iolinki_iodd_const_IOLINK_OD_HANDLER_NONE']
        for table_index, table in enumerate(tables):
            for element, node in enumerate(table['elements']):
                prefix = f'iolinki_iodd_probe_{table_index}_{element}'
                where = f"{source}: {table['symbol']}[{element}]"
                index = values[prefix + '_index']
                subindex = values[prefix + '_subindex']
                max_subindex = values[prefix + '_max_subindex']
                if (0x0004 <= index <= 0x000B) or (0x001C <= index <= 0x001F) or \
                        index == 0x00FF:
                    raise ExtractionError(
                        f'{where}: variable index 0x{index:04X} is reserved by Table B.8; an '
                        'application table cannot claim it')
                if index < 0x0040 and not 0x0018 <= index <= 0x001A:
                    raise ExtractionError(
                        f'{where}: variable index 0x{index:04X} is a standard object index; an '
                        'application table may only use 0x0018-0x001A or 0x0040 and above')
                if values[prefix + '_handler'] != handler_none:
                    raise ExtractionError(
                        f'{where}: the entry reuses built-in handler '
                        f'{values[prefix + "_handler"]}; an application entry must set handler = '
                        'IOLINK_OD_HANDLER_NONE')
                kind = datatypes.get(values[prefix + '_datatype'])
                if kind is None:
                    raise ExtractionError(
                        f'{where}: unknown datatype code {values[prefix + "_datatype"]}')
                backend = backends.get(values[prefix + '_backend'])
                if backend is None:
                    raise ExtractionError(
                        f'{where}: unknown backend {values[prefix + "_backend"]}')
                write_semantics = semantics.get(values[prefix + '_write_semantics'])
                storage = storages.get(values[prefix + '_storage'])
                policy = values[prefix + '_access']
                if backend == 'STORAGE':
                    mask = _storage_mask(policy, access, where)
                else:
                    mask = _handler_mask(policy, values, prefix, access, write_semantics, where)
                if not mask & (access['READ'] | access['WRITE']):
                    raise ExtractionError(
                        f'{where}: the entry has no access direction, so it can never be read or '
                        'written; give it a read direction, a write direction or a TRIGGER action')
                access_rights = _access_rights(mask, access, where)
                if write_semantics is None:
                    raise ExtractionError(
                        f'{where}: unknown write semantics {values[prefix + "_write_semantics"]}')
                if storage is None:
                    raise ExtractionError(
                        f'{where}: unknown storage code {values[prefix + "_storage"]}')
                if write_semantics == 'TRIGGER':
                    if backend == 'STORAGE' and values[prefix + '_on_change_null']:
                        raise ExtractionError(
                            f'{where}: a TRIGGER entry has no on_change action, so it could never '
                            'be triggered')
                    if storage != 'VOLATILE':
                        raise ExtractionError(
                            f'{where}: a TRIGGER entry declares storage {storage}; a trigger '
                            'performs an action and stores no value')
                if subindex != 0 or max_subindex > 0:
                    raise ExtractionError(
                        f'{where}: IODD variables have no subindex attribute, but this entry '
                        f'declares subindex {subindex} with max_subindex {max_subindex}; declare '
                        'each element under its own index')
                writable = (mask & access['WRITE']) != 0
                hooks = (not values[prefix + '_validate_null']) or \
                    (not values[prefix + '_on_change_null'])
                if not writable and hooks:
                    raise ExtractionError(
                        f'{where}: the entry is read-only but binds validate/on_change write '
                        'hooks, which would never run')
                if values[prefix + '_name_null']:
                    raise ExtractionError(
                        f'{where}: the entry name is NULL; an IODD variable needs a text')
                lengths[(table_index, element)] = values[prefix + '_name_length']
                if backend == 'STORAGE':
                    if values[prefix + '_u_storage_value_null']:
                        raise ExtractionError(
                            f'{where}: a STORAGE entry has no value pointer; the initialization '
                            'self-check rejects it')
                    if kind == 'OCTET_STRING' and \
                            values[prefix + '_u_storage_str_len_null']:
                        raise ExtractionError(
                            f'{where}: a STORAGE OctetString entry has no current-length pointer; '
                            'the initialization self-check rejects it')
                if kind == 'OCTET_STRING':
                    block_len = values[prefix + '_block_len']
                    if not 1 <= block_len <= 232:
                        raise ExtractionError(
                            f'{where}: OctetString block length {block_len} outside 1..232')
                    if backend == 'STORAGE':
                        capacity = values[prefix + '_capacity']
                        if capacity < block_len:
                            raise ExtractionError(
                                f'{where}: declared capacity {capacity} is below the protocol '
                                f'block length {block_len}')
                    variable = _variable(index, None, kind, block_len * 8, access_rights)
                else:
                    bit_length = SCALAR_WIDTHS.get(kind, 1)
                    low, high = _range_bounds(values, prefix, kind, where)
                    variable = _variable(index, None, kind, bit_length, access_rights, low, high)
                    _apply_default(variable, kind, values[prefix + '_scalar_default'],
                                   write_semantics, where)
                key = (index, subindex)
                if key in seen:
                    raise ExtractionError(
                        f'{where}: duplicate variable index {index} (subindex {subindex})')
                seen.add(key)
                entries.append((table_index, element, variable))
        names = _names(config, preprocessed, tables, lengths, workdir, source)
        variables = []
        for table_index, element, variable in entries:
            variable['name'] = names[(table_index, element)]
            variables.append(variable)
    return variables
