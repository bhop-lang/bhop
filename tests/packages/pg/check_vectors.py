"""Independently verify the golden wire images against their calls and outcomes.

Only the fixed protocol 3.0 profile in protocol.txt, not a driver. No network.
"""
import json
from pathlib import Path
from struct import pack


def string(value):
    return value.encode('utf-8') + b'\0'


def values(items):
    body = pack('!h', len(items))
    for value in items:
        if value is None:
            body += pack('!i', -1)
        else:
            raw = value.encode('utf-8')
            body += pack('!i', len(raw)) + raw
    return body


def frame(tag, body=b''):
    return tag + pack('!i', 4 + len(body)) + body


def frontend(call):
    op = call['op']
    if op == 'startup':
        yield frame(b'', pack('!I', 3 << 16) + b'user\0' + string(call['user']) +
                    b'database\0' + string(call['database']) + b'\0')
    elif op == 'terminate':
        yield frame(b'X')
    elif op == 'simple':
        yield frame(b'Q', string(call['sql']))
    elif op == 'extended':
        yield frame(b'P', b'\0' + string(call['sql']) + pack('!h', 0))
        yield frame(b'B', bytes(4) + values(call['params']) + bytes(2))
        yield frame(b'D', b'P\0')
        yield frame(b'E', bytes(5))
        yield frame(b'S')
    else:
        raise ValueError(f'unknown operation: {op}')


def description(columns, oids):
    if len(columns) != len(oids):
        raise ValueError('missing column type')
    body = pack('!h', len(columns))
    for name, oid in zip(columns, oids):
        width = {23: 4, 25: -1}[oid]  # int4, text
        body += string(name) + pack('!IhIhih', 0, 0, oid, width, -1, 0)
    return frame(b'T', body)


def diagnostic(severity, code, message):
    return (b'S' + string(severity) + b'V' + string(severity) + b'C' + string(code) +
            b'M' + string(message) + b'\0')


def backend(call, want):
    op = call['op']
    if op == 'terminate':
        return
    if 'sqlstate' in want:
        severity = 'FATAL' if op == 'startup' else 'ERROR'
        yield frame(b'E', diagnostic(severity, want['sqlstate'], want['message']))
        if op == 'startup':
            return
    elif op == 'startup':
        yield frame(b'R', pack('!i', 0))
        for name, value in want['parameters'].items():
            yield frame(b'S', string(name) + string(value))
        yield frame(b'K', pack('!ii', want['pid'], 123))
    elif want.get('error') == 'unexpected-eof':
        yield description(['n'], [23])
        yield frame(b'D', values(['1']))[:-1]
        return
    elif want.get('empty'):
        yield frame(b'I')
    else:
        if op == 'extended':
            yield frame(b'1')
            yield frame(b'2')
            if 'columns' not in want:
                yield frame(b'n')
        for message in want.get('notices', []):
            yield frame(b'N', diagnostic('NOTICE', '00000', message))
        if 'columns' in want:
            yield description(want['columns'], want['oids'])
            for row in want['rows']:
                if len(row) != len(want['columns']):
                    raise ValueError('column count mismatch')
                yield frame(b'D', values(row))
        if 'affected' in want and want['tag'] != f"UPDATE {want['affected']}":
            raise ValueError('affected count mismatch')
        yield frame(b'C', string(want['tag']))
        for pid, channel, payload in want.get('notifications', []):
            yield frame(b'A', pack('!i', pid) + string(channel) + string(payload))
    yield frame(b'Z', want['status'].encode('ascii'))


def check(text):
    names = set()
    count = 0
    for block in text.strip().split('\n\n'):
        header, *lines = block.splitlines()
        if not header.startswith('case ') or header in names:
            raise ValueError(f'invalid or duplicate case: {header}')
        names.add(header)
        call = None
        for line in lines:
            key, _, arg = line.partition(' ')
            if key == 'call' and call is None:
                call = json.loads(arg)
                frames = []
            elif key in ('>', '<') and call is not None:
                frames.append((key, bytes.fromhex(arg.removesuffix(' -'))))
            elif key == 'eof' and call is not None:
                frames.append(('eof', b''))
            elif key == 'want' and call is not None:
                want = json.loads(arg)
                expected = [('>', data) for data in frontend(call)]
                expected.extend(('<', data) for data in backend(call, want))
                if want.get('error') == 'unexpected-eof':
                    expected.append(('eof', b''))
                if expected != frames:
                    raise ValueError(f'{header}: wire mismatch for {call}')
                count += 1
                call = None
            else:
                raise ValueError(f'{header}: unexpected line {line!r}')
        if call is not None or not lines:
            raise ValueError(f'{header}: incomplete script')
    print(f'PASS golden wire bytes: {len(names)} scenarios, {count} turns')


if __name__ == '__main__':
    check(Path(__file__).with_name('protocol.txt').read_text(encoding='utf-8'))
