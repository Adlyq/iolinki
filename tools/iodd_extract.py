#!/usr/bin/env python3
"""从 C 对象字典表提取 IODD 变量描述。

C 表是参数元数据的唯一事实源。提取只使用编译器给出的语义：Clang AST 提供
表变量、元素划分与字段布局，编译器常量折叠提供字段值。两者都必须来自调用
方显式给出的编译配置（`--cc`、`--target`、`--cflag`）；本模块不读取
`compile_commands.json`，也不把宿主 ABI 当作目标 ABI。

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

C_ESCAPES = {'n': '\n', 't': '\t', 'r': '\r', '0': '\0', '\\': '\\', '"': '"', "'": "'"}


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


def _first_string_literal(node):
    for child in _walk(node):
        if child.get('kind') == 'StringLiteral':
            return child.get('value')
    return None


def _unescape(literal, where):
    text = literal[1:-1]
    result, index = [], 0
    while index < len(text):
        char = text[index]
        if char != '\\':
            result.append(char)
            index += 1
            continue
        index += 1
        if index >= len(text):
            raise ExtractionError(f'{where}: unterminated escape in the entry name')
        escape = text[index]
        if escape in C_ESCAPES:
            result.append(C_ESCAPES[escape])
            index += 1
        elif escape == 'x':
            digits = re.match(r'[0-9A-Fa-f]+', text[index + 1:])
            if not digits:
                raise ExtractionError(f'{where}: malformed \\x escape in the entry name')
            result.append(chr(int(digits.group(0), 16)))
            index += 1 + len(digits.group(0))
        else:
            raise ExtractionError(
                f'{where}: unsupported escape "\\{escape}" in the entry name; use a plain string')
    return ''.join(result)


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


VALUE_FIELDS = ('index', 'datatype', 'access', 'write_semantics', 'backend', 'block_len',
                'capacity', 'range_min', 'range_max', 'scalar_default')
HANDLER_FIELDS = ('u_handler_read', 'u_handler_write')
NULLABLE_FIELDS = ('name', 'validate', 'on_change')

def _accessor(node, path):
    text = f'({node})'
    for step in path:
        text += '.' + step if step else ''
    return text


def _probe_calls(layout, tables):
    """为每个字段生成 (探针名, C 表达式)。

    值字段求值，指针字段只求值 NULL/非 NULL——那是编译器对初始化器的判定，
    不是对表达式文本的解释。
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
                elif name in NULLABLE_FIELDS or name in HANDLER_FIELDS:
                    probes.append((f'{prefix}_{element}_{name}_null',
                                   f'({_accessor(entry, path)} == 0) ? 1ULL : 0ULL'))
    for label in list(DT_CONSTANTS) + list(SEMANTICS_CONSTANTS) + list(ACCESS_CONSTANTS) + \
            list(BACKEND_CONSTANTS):
        probes.append((f'iolinki_iodd_const_{label}', f'(unsigned long long) ({label})'))
    return probes


PROBE_DEFINE = re.compile(
    r'^define [^\n]*@(iolinki_[A-Za-z0-9_]+)\(\)[^\n]*\n(?:[^\n]*\n)*?\s*ret i\d+ (-?\d+)',
    re.M)


def _evaluate(config, source, layout, tables):
    """让编译器在目标 ABI 下折叠每个字段；未折叠成常量的字段显式失败。"""
    probes = _probe_calls(layout, tables)
    lines = [f'#include "{source}"', '']
    # 每个探针都是外部链接函数：编译器必须保留它，字段值因此以 `ret` 常量出现。
    for name, expression in probes:
        lines.append(f'unsigned long long {name}(void) {{ return {expression}; }}')
    with tempfile.TemporaryDirectory(prefix='iolinki-iodd-probe-') as temporary:
        path = Path(temporary) / 'probe.c'
        path.write_text('\n'.join(lines) + '\n')
        output = Path(temporary) / 'probe.ll'
        command = [config.cc, '-std=c99', '--target=' + config.target,
                   '-O2', '-w', '-S', '-emit-llvm', '-o', str(output), str(path)]
        command[1:1] = list(config.cflags)
        _run(command, 'probing the C object dictionary')
        text = output.read_text()
    values = {}
    for match in PROBE_DEFINE.finditer(text):
        values[match.group(1)] = int(match.group(2))
    missing = [name for name, _ in probes if name not in values]
    if missing:
        raise ExtractionError(
            'the compiler did not treat these entry fields as compile-time constants under the '
            'given configuration: ' + ', '.join(missing[:6]) + (' ...' if len(missing) > 6 else ''))
    return values


def _ast_tree(config, source):
    command = [config.cc, '-std=c99', '--target=' + config.target, '-w',
               '-fsyntax-only', '-Xclang', '-ast-dump=json', str(source)]
    command[1:1] = list(config.cflags)
    try:
        tree = json.loads(_run(command, 'parsing the C object dictionary'))
    except json.JSONDecodeError as error:
        raise ExtractionError('the compiler did not produce a readable AST') from error
    return _Ast(tree)


def _constants(values):
    """把编译器求出的枚举值映射回名称；access 保留 `{名称: 值}` 供位运算使用。"""

    def lookup(label):
        return values['iolinki_iodd_const_' + label]

    datatypes = {lookup(name): label for name, label in DT_CONSTANTS.items()}
    semantics = {lookup(name): label for name, label in SEMANTICS_CONSTANTS.items()}
    access = {name[len('IOLINK_OD_ACCESS_'):]: lookup(name) for name in ACCESS_CONSTANTS}
    backends = {lookup(name): label for name, label in BACKEND_CONSTANTS.items()}
    return datatypes, semantics, access, backends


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


def _entry_name(element, where):
    literal = _first_string_literal(element)
    if literal is None:
        raise ExtractionError(f'{where}: the entry name is not a string literal')
    return _unescape(literal, where)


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
    编译器在目标 ABI 下的常量折叠。任何一步无法确定都是异常，不是默认值。
    """
    source = Path(source).resolve()
    if not source.is_file():
        raise ExtractionError(f'OD source not found: {source}')
    ast = _ast_tree(config, source)
    layout = ast.layout()
    tables = _tables(ast, source)
    values = _evaluate(config, source, layout, tables)
    datatypes, semantics, access, backends = _constants(values)
    variables, seen = [], set()
    for table_index, table in enumerate(tables):
        for element, node in enumerate(table['elements']):
            prefix = f'iolinki_iodd_probe_{table_index}_{element}'
            where = f"{source}: {table['symbol']}[{element}]"
            index = values[prefix + '_index']
            if not 16 <= index <= 65535:
                raise ExtractionError(f'{where}: variable index {index} out of range')
            if index in seen:
                raise ExtractionError(f'{where}: duplicate variable index {index}')
            seen.add(index)
            backend = backends.get(values[prefix + '_backend'])
            if backend is None:
                raise ExtractionError(
                    f'{where}: unknown backend {values[prefix + "_backend"]}')
            write_semantics = semantics.get(values[prefix + '_write_semantics'])
            if write_semantics is None:
                raise ExtractionError(
                    f'{where}: unknown write semantics {values[prefix + "_write_semantics"]}')
            kind = datatypes.get(values[prefix + '_datatype'])
            if kind is None:
                raise ExtractionError(
                    f'{where}: unknown datatype code {values[prefix + "_datatype"]}')
            mask = values[prefix + '_access']
            if backend == 'HANDLER':
                # 与 `src/od.c:od_entry_access` 相同的规则：access 只承载锁策略，
                # 方向由 callbacks 推导；TRIGGER 的动作是 on_change。
                if mask & (access['READ'] | access['WRITE']):
                    raise ExtractionError(
                        f'{where}: a HANDLER entry carries direction bits in access; only the '
                        'lock policy belongs there')
                mask = mask & access['LOCK_PARAM']
                if not values[prefix + '_u_handler_read_null']:
                    mask |= access['READ']
                action = values[prefix + '_u_handler_write_null']
                if write_semantics == 'TRIGGER':
                    if not action:
                        raise ExtractionError(
                            f'{where}: a TRIGGER entry declares a write callback; the action is '
                            'on_change, so that write backend would never run')
                    if values[prefix + '_on_change_null']:
                        raise ExtractionError(
                            f'{where}: a TRIGGER entry has no on_change action, so it could never '
                            'be triggered (the write direction is derived from on_change)')
                    action = values[prefix + '_on_change_null']
                if not action:
                    mask |= access['WRITE']
            name = _entry_name(node, where)
            if kind == 'OCTET_STRING':
                block_len = values[prefix + '_block_len']
                if not 1 <= block_len <= 232:
                    raise ExtractionError(
                        f'{where}: OctetString block length {block_len} outside 1..232')
                if backend == 'STORAGE':
                    capacity = values[prefix + '_capacity']
                    if capacity < block_len:
                        raise ExtractionError(
                            f'{where}: declared capacity {capacity} is below the protocol block '
                            f'length {block_len}')
                variable = _variable(index, name, kind, block_len * 8,
                                     _access_rights(mask, access, where))
            else:
                bit_length = SCALAR_WIDTHS.get(kind, 1)
                low, high = values[prefix + '_range_min'], values[prefix + '_range_max']
                if kind == 'BOOL' and (low > high or high > 1):
                    raise ExtractionError(
                        f'{where}: BooleanT range [{low}, {high}] exceeds the 0..1 domain')
                if low > high:
                    raise ExtractionError(f'{where}: lower bound {low} exceeds upper bound {high}')
                variable = _variable(index, name, kind, bit_length,
                                     _access_rights(mask, access, where), low, high)
                _apply_default(variable, kind, values[prefix + '_scalar_default'],
                               write_semantics, where)
            variables.append(variable)
    return variables
