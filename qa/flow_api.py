"""Exercise value flow through the public ABI, including IDE buffer lifetimes."""
import ctypes as c
import json
from pathlib import Path
import sys
import tempfile
import threading

from stream import invoke
from c_api import Handle, Size, U32, View, ingest, load

Read = c.CFUNCTYPE(c.c_int32, Handle, View, c.POINTER(View))
Write = c.CFUNCTYPE(c.c_int32, Handle, View)
PathBytes = c.c_char_p
SOURCE = ('#if TRACE_ME\rclass C {\r  int F(string num) {\r'
          '    if (num == null) return 1;\r    return 0;\r  }\r'
          '  int G(string arg) { return F(arg); }\r}\r#endif\r')
FILE = b'src/C.cs'
CHECK, PARAM = b'src/C.cs:4:9', b'src/C.cs:3:16'
PROJECT = b'<Project><PropertyGroup><DefineConstants>TRACE_ME</DefineConstants></PropertyGroup></Project>'


def library(path):
    """Pin callback types and all pointer widths for the host ABI."""
    api = load(path)
    api.ct_flow_open.argtypes = [PathBytes, PathBytes, Read, Handle, c.POINTER(Handle)]
    api.ct_flow_close.argtypes = [Handle]
    api.ct_flow_close.restype = None
    api.ct_flow_query.argtypes = [Handle, c.POINTER(PathBytes), Size, U32, Size, Write, Handle]
    return api


def query(api, handle, *points, direction=0, budget=100, expected=0, abort=False):
    """A failing analysis must leave the output callback untouched."""
    documents = []

    @Write
    def write(context, view):
        """Copy the transient view before returning to the library."""
        documents.append(view.read())
        return -1 if abort else 0

    roots = (PathBytes * len(points))(*points)
    status = api.ct_flow_query(handle, roots, len(points), direction, budget, write, None)
    assert status == expected, (status, expected, api.ct_last_error())
    if expected:
        assert api.ct_last_error() and len(documents) == int(abort)
        return api.ct_last_error()
    assert len(documents) == 1
    return json.loads(documents[0])


def buffers(api, snapshot):
    """Check lazy reads, retries, multi-root sharing, cache hits and cancellation."""
    reads = []
    bodies = [None, b'// stale', SOURCE.replace('\r', '\n').encode()]
    owner = None

    @Read
    def read(context, path, output):
        """Emulate one reusable IDE source buffer."""
        nonlocal owner
        reads.append(path.read())
        if not bodies:
            return -1
        data = bodies.pop(0)
        if data is None:
            return -1
        owner = c.create_string_buffer(data)
        output[0] = View(c.addressof(owner), len(data))
        return 0

    handle = Handle()
    assert api.ct_flow_open(bytes(snapshot), b'.', read, None, c.byref(handle)) == -1
    assert not handle.value
    assert api.ct_flow_open(bytes(snapshot), None, read, None, c.byref(handle)) == 0, api.ct_last_error()
    try:
        for bad in (b'../C.cs:4:9', b'/C.cs:4:9', b'src/Absent.cs:4:9', b'src/C.cs:0:9', None):
            query(api, handle, bad, expected=-1)
        query(api, handle, CHECK, direction=3, expected=-1)
        query(api, handle, expected=-1)
        query(api, handle, CHECK, budget=0, expected=-1)
        query(api, handle, CHECK, budget=100001, expected=-1)
        query(api, handle, *([CHECK] * 65), expected=-1)
        assert not reads
        query(api, handle, CHECK, expected=-3)
        assert b'stale' in query(api, handle, CHECK, expected=-2)
        result = query(api, handle, CHECK, PARAM, direction=2)
        assert result['parsedFiles'] == 1 and len(result['roots']) == 2, result
        assert [root['point'] for root in result['roots']] == [CHECK.decode(), PARAM.decode()]
        assert any(edge['relation'] == 'argument' for edge in result['edges'])
        query(api, handle, CHECK, b'src/Absent.cs:4:9', expected=-1)
        again = query(api, handle, PARAM, direction=1)
        assert again['parsedFiles'] == 0 and again['edges']
        assert query(api, handle, CHECK, budget=1)['status'] == 'budget-exhausted'
        query(api, handle, CHECK, expected=-3, abort=True)
        assert reads == [FILE.decode()] * 3
    finally:
        api.ct_flow_close(handle)


def batches(api, base):
    """Exercise concurrent parsing without concurrent reads or borrowed buffers."""
    sizes = [10000, 12000, 13000, 100, 300000, 8000, 6000, 7000]
    bodies = {}
    for i, size in enumerate(sizes):
        body = f'class File{i} {{\n int Foo(int x) {{ return x; }}\n}} //'
        bodies[f'Src{i}.cs'] = body.encode()+b'*'*size
    snapshot = base/'grouped'
    ingest(api, snapshot, [(k.encode(), v) for k, v in bodies.items()])
    owner = threading.get_ident()
    reads = []
    buffer = c.create_string_buffer(max(map(len, bodies.values())))
    cancel_at = 'Src1.cs'

    @Read
    def read(context, path, output):
        """Overwrite the same allocation on every call to expose lifetime bugs."""
        name = path.read()
        reads.append((name, threading.get_ident()))
        if name == cancel_at:
            return -1
        data = bodies[name]
        buffer.value = data
        output[0] = View(c.addressof(buffer), len(data))
        return 0

    handle = Handle()
    assert api.ct_flow_open(bytes(snapshot), None, read, None, c.byref(handle)) == 0
    try:
        points = [name.encode()+b':2:26' for name in bodies]
        query(api, handle, *points, expected=-3)
        assert reads == [('Src0.cs', owner), ('Src1.cs', owner)]
        reads.clear()
        cancel_at = None
        result = query(api, handle, *points, points[0])
        assert result['parsedFiles'] == len(bodies)
        assert reads == [(name, owner) for name in bodies]
        assert result['roots'][0] == result['roots'][-1]
        for i, entry in enumerate(result['roots'][:-1]):
            node = result['nodes'][entry['node']]
            assert node['file'] == f'Src{i}.cs' and node['method'] == f'File{i}.Foo(int)'
        result['parsedFiles'] = 0
        assert result == query(api, handle, *points, points[0])
        assert len(reads) == len(bodies)
    finally:
        api.ct_flow_close(handle)


def eviction(api, base):
    """Exceed the 128-file cache. A fresh read must recheck the manifest."""
    root = base / 'many'
    root.mkdir()
    snapshot = base / 'index'
    changes = []
    for i in range(129):
        file = f'C{i}.cs'
        text = f'class C{i} {{\n int F(int x) {{ return x; }}\n}}'.encode()
        changes.append((file.encode(), text))
        (root / file).write_bytes(text)
    ingest(api, snapshot, changes, flags=0)
    handle = Handle()
    assert api.ct_flow_open(bytes(snapshot), bytes(root), Read(), None, c.byref(handle)) == 0
    try:
        for name, _ in changes:
            assert query(api, handle, name + b':2:12')['parsedFiles'] == 1
        assert query(api, handle, b'C128.cs:2:12')['parsedFiles'] == 0
        (root / 'C0.cs').write_bytes(b'// stale')
        assert b'stale' in query(api, handle, b'C0.cs:2:12', expected=-2)
    finally:
        api.ct_flow_close(handle)


def directory(api, snapshot, root):
    """Reject links at any depth, even if the target bytes match exactly."""
    handle = Handle()
    assert api.ct_flow_open(bytes(snapshot), bytes(root), Read(), None, c.byref(handle)) == 0
    try:
        outside = root.parent / 'other'
        outside.mkdir()
        (outside / 'C.cs').write_bytes(SOURCE.encode('utf-16'))
        folder = root / 'src'
        folder.symlink_to(outside)
        query(api, handle, CHECK, expected=-2)
        folder.unlink()
        folder.mkdir()
        path = folder / 'C.cs'
        path.symlink_to(outside / 'C.cs')
        query(api, handle, CHECK, expected=-2)
        path.unlink()
        path.write_bytes(SOURCE.encode('utf-16'))
        assert query(api, handle, CHECK)['parsedFiles'] == 1
    finally:
        api.ct_flow_close(handle)


def http_flow(api, base):
    """Verify the same cross-file projections through an IDE source provider."""
    root = Path(__file__).with_name('trace_http')
    files = {p.name.encode(): p.read_bytes() for p in sorted(root.iterdir())
             if p.suffix in ('.cs', '.csproj')}
    snapshot = base / 'http'
    ingest(api, snapshot, list(files.items()))
    buffers_by_path = {k.decode(): c.create_string_buffer(v) for k, v in files.items()}
    handle = Handle()
    reads = []

    @Read
    def source(context, path, output):
        """Borrow the immutable bytes for this source generation."""
        name = path.read()
        reads.append(name)
        data = buffers_by_path.get(name)
        if data is None:
            return -1
        output[0] = View(c.addressof(data), len(data)-1)
        return 0

    assert api.ct_flow_open(bytes(snapshot), None, source, None, c.byref(handle)) == 0
    try:
        origin, store = b'Controller.cs:4:47', b'Controller.cs:8:18'
        result = query(api, handle, origin, store, direction=2, budget=500)
        assert result['roots'][1]['coverage'] == 'unknown'
        assert {'member-state', 'track', 'flush'} <= {e['relation'] for e in result['edges']}
        assert any(n.get('source') == 'http-binding' and n.get('projection') == 'Items[].Num'
                   for n in result['nodes'])
        replay = query(api, handle, store, budget=500)
        assert replay['parsedFiles'] == 0 and len(reads) == len(set(reads))
    finally:
        api.ct_flow_close(handle)


def page_queries(api, snapshot, root, names):
    """
    Compare cold and cached lookups in a temporary source tree.

    Open snapshot via api with root supplying files in names order. Mutate the
    last file to check stale reads before and after reopening. Return the warm
    report and the diagnostic bytes. A mismatch raises AssertionError.
    """
    handle = Handle()
    points = [name.encode() + b':4:24' for name in names]
    changed = root / names[-1]
    original = changed.read_bytes()
    assert api.ct_flow_open(bytes(snapshot), bytes(root), Read(), None, c.byref(handle)) == 0
    try:
        changed.write_bytes(b'// stale')
        error = query(api, handle, points[-1], expected=-2)
        assert b'stale' in error and names[-1].encode() in error, error
        changed.write_bytes(original)
        report = query(api, handle, *points)
        assert report['status'] == 'complete' and report['parsedFiles'] == len(points)
        files = [report['nodes'][entry['node']]['file'] for entry in report['roots']]
        assert files == names, files
        report['parsedFiles'] = 0
        assert query(api, handle, *points) == report
    finally:
        api.ct_flow_close(handle)

    # Reopening must drop even the cached successful read of the edited file.
    changed.write_bytes(b'// stale')
    assert api.ct_flow_open(bytes(snapshot), bytes(root), Read(), None, c.byref(handle)) == 0
    try:
        assert query(api, handle, points[-1], expected=-2) == error
    finally:
        api.ct_flow_close(handle)
        changed.write_bytes(original)
    return report, error


def page_boundaries(api, cli, base):
    """
    Exercise two full pages and a short tail in plain and documented indexes.

    Use cli to create directory and CTA fixtures under temporary base. Raise
    AssertionError if api returns different paths, facts or diagnostics.
    """
    root = base / 'pages'
    root.mkdir()
    names = []
    for number in range(129):
        # Mix inline and heap-backed keys, sharing prefixes across both restarts.
        prefix = 'A' if number < 70 else 'LongSharedPrefixBeyondInlineStorage'
        name = f'{prefix}{number:03}.cs'
        names.append(name)
        body = (f'#if TRACE_ME\nclass C{number} {{\n /// <summary>Page probe.</summary>\n'
                ' int F(int x) { return x; }\n}\n#endif\n')
        (root / name).write_text(body, encoding='utf-8')
    (root / 'Z.csproj').write_bytes(PROJECT)
    probes = [names[i] for i in (0, 62, 63, 64, 126, 127, 128)]
    results = []
    for kind in ('plain', 'docs'):
        folder = base / f'pages-{kind}'
        archive = folder.with_suffix('.cta')
        flags = ['--semantic', '--incremental', '--segmented']
        if kind == 'docs':
            flags.append('--docs')
        invoke(cli, 'build', root, folder, *flags)
        invoke(cli, 'pack', folder, archive)
        for snapshot in (folder, archive):
            results.append(page_queries(api, snapshot, root, probes))
    assert all(result == results[0] for result in results)


def main():
    """
    Check C# flow with a shared library and optionally a matching CLI.

    A second path argument enables directory and archive parity checks.
    """
    api = library(sys.argv[1])
    with tempfile.TemporaryDirectory() as temp:
        base = Path(temp)
        changes = [(b'App.csproj', PROJECT), (FILE, SOURCE.encode('utf-16'))]
        changes += [(f'ignore/{i}.cs'.encode(), b'// unrelated') for i in range(70)]
        for flags in (1, 5):
            snapshot = base / str(flags)
            ingest(api, snapshot, changes, flags=flags)
            buffers(api, snapshot)
        root = base / 'source'
        root.mkdir()
        directory(api, snapshot, root)
        batches(api, base)
        http_flow(api, base)
        eviction(api, base)
        if len(sys.argv) > 2:
            page_boundaries(api, sys.argv[2], base)
        api.ct_flow_close(None)
    print('flow API passed')


if __name__ == '__main__':
    main()
