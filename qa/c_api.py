"""Exercise the public ABI from plain C, Python ctypes and optionally .NET."""
import ctypes as c
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

U32, Size, Handle = c.c_uint32, c.c_size_t, c.c_void_p


class Options(c.Structure):
    _fields_ = [('size', U32), ('flags', U32), ('blocks', U32)]


class Change(c.Structure):
    _fields_ = [('path', c.c_char_p), ('data', c.c_char_p), ('size', Size), ('operation', U32)]


class View(c.Structure):
    _fields_ = [('data', Handle), ('size', Size)]

    def read(self):
        """Copy the borrowed bytes while the snapshot remains open."""
        return c.string_at(self.data, self.size).decode()


class Info(c.Structure):
    _fields_ = [('nodes', U32), ('edges', U32), ('sites', U32), ('metadata_json', View)]


class Node(c.Structure):
    _fields_ = [(name, U32) for name in ('line', 'column', 'outgoing', 'incoming')]
    _fields_ += [(name, View) for name in ('file', 'name', 'kind', 'signature', 'provider')]


class Site(c.Structure):
    _fields_ = [(name, U32) for name in ('source', 'target', 'line', 'column')]
    _fields_ += [('name', View), ('reason', View)]


Next = c.CFUNCTYPE(c.c_int32, Handle, c.POINTER(Change))


def load(library):
    """Declare widths explicitly so pointers survive 64-bit FFI calls."""
    api = c.CDLL(library)
    api.ct_last_error.restype = c.c_char_p
    api.ct_ingest.argtypes = [c.c_char_p, c.c_char_p, U32, Next, Handle]
    api.ct_ingest_ex.argtypes = [c.c_char_p, c.c_char_p, c.POINTER(Options), Next, Handle]
    api.ct_get_info.argtypes = [Handle, c.POINTER(Info)]
    api.ct_open.argtypes = [c.c_char_p, c.POINTER(Handle)]
    api.ct_close.argtypes = [Handle]
    api.ct_close.restype = None
    api.ct_verify.argtypes = [Handle]
    api.ct_get_node.argtypes = [Handle, U32, c.POINTER(Node)]
    api.ct_get_site.argtypes = [Handle, U32, U32, U32, c.POINTER(Site)]
    api.ct_exact.argtypes = [Handle, c.c_char_p, c.POINTER(U32), Size, c.POINTER(Size)]
    api.ct_find_stable.argtypes = [Handle, c.c_char_p, c.c_char_p, c.POINTER(U32)]
    api.ct_stable_id.argtypes = [Handle, U32, c.POINTER(c.c_char)]
    assert api.ct_abi_version() == 1
    return api


def ingest(api, target, changes, previous=None, flags=1, *, options=...):
    """Keep every byte string alive across the native read after callback return."""
    entries = iter(changes)

    @Next
    def supply(context, out):
        """Use None for deletion and a zero-length byte string for an empty PUT."""
        try:
            entry = next(entries, None)
            if entry is None:
                return 0
            path, body = entry
            out[0] = Change(path, body, len(body or b''), body is None)
            return 1
        except BaseException:
            # A ctypes callback must signal failure to C even on interruption.
            return -1

    base = bytes(previous) if previous else None
    # Omitting options exercises the original ABI. Explicit None sends NULL to ct_ingest_ex.
    if options is ...:
        status = api.ct_ingest(bytes(target), base, 0 if previous else flags, supply, None)
    else:
        status = api.ct_ingest_ex(bytes(target), base, options, supply, None)
    assert status == 0, api.ct_last_error()


def find(api, snapshot, name, expected=0):
    """Require a single result unless checking the bounded prefix status."""
    result, count = U32(), Size()
    status = api.ct_exact(snapshot, name, c.byref(result), 1, c.byref(count))
    assert status == expected and count.value == 1, (name, status, api.ct_last_error())
    return result.value


def check(api, folder, target, line):
    """Follow the retargeted call in both directions and retain only the stable key."""
    snapshot = Handle()
    assert api.ct_open(bytes(folder), c.byref(snapshot)) == 0, api.ct_last_error()
    try:
        assert api.ct_verify(snapshot) == 0
        caller = find(api, snapshot, b'Route')
        target_id = find(api, snapshot, target)
        find(api, snapshot, b'Overload', 1)
        node, site = Node(), Site()
        assert api.ct_get_node(snapshot, caller, c.byref(node)) == 0
        assert node.file.read() == 'путь/Caller.cs' and node.line == line
        assert node.name.read() == 'Route' and node.outgoing == 1
        assert api.ct_get_site(snapshot, caller, 0, 0, c.byref(site)) == 0
        assert (site.source, site.target) == (caller, target_id)
        assert api.ct_get_site(snapshot, target_id, 1, 0, c.byref(site)) == 0
        assert (site.source, site.target) == (caller, target_id)
        stable = c.create_string_buffer(33)
        assert api.ct_stable_id(snapshot, caller, stable) == 0
        assert len(stable.value) == 32
        found = U32()
        assert api.ct_find_stable(snapshot, b'Route', stable.value, c.byref(found)) == 0
        assert found.value == caller
        return stable.value
    finally:
        api.ct_close(snapshot)


def check_options(api, root):
    """Check profile validation, inheritance and byte parity with the original ABI."""
    size = c.sizeof(Options)
    consumed = False

    @Next
    def unexpected(context, out):
        """Expose even an EOF probe on a rejected request."""
        nonlocal consumed
        consumed = True
        return 0

    dest = root / 'rejected'
    for options in (Options(size-1, 0, 0), Options(size, 0x80000000, 0),
                    Options(size, 0, 0x80000000), Options(size, 8, 1)):
        assert api.ct_ingest_ex(bytes(dest), None, options, unexpected, None) == -1
        assert api.ct_last_error() and not consumed and not dest.exists()

    # Only branches and lambdas should survive the disabled loop around them.
    before, after = root / 'partial', root / 'edited'
    body = b'def f(xs):\n    for x in xs:\n        if x: return lambda: x\n'
    changes = [(b'a.py', body)]
    mask = 2 | 8
    ingest(api, before, changes, options=Options(size, 0, mask))
    assert api.ct_ingest_ex(bytes(dest), bytes(before), Options(size, 0, 0), unexpected, None) == -1
    assert api.ct_last_error() and not consumed and not dest.exists()
    ingest(api, after, [(b'a.py', b'\n' + body)], before, options=None)
    snapshot = Handle()
    assert api.ct_open(bytes(after), c.byref(snapshot)) == 0
    try:
        info, site = Info(), Site()
        assert api.ct_get_info(snapshot, c.byref(info)) == 0
        metadata = json.loads(info.metadata_json.read())
        assert metadata['structure'] is True and metadata['structureBlocks'] == mask
        branch = find(api, snapshot, b'if')
        assert api.ct_get_site(snapshot, branch, 1, 0, c.byref(site)) == 0
        assert site.reason.read() == 'contains' and site.source == find(api, snapshot, b'f')
        assert api.ct_get_site(snapshot, find(api, snapshot, b'lambda'), 1, 0, c.byref(site)) == 0
        assert site.reason.read() == 'contains' and site.source == branch and site.line == 4
    finally:
        api.ct_close(snapshot)

    # All blocks and no options both have exact legacy equivalents.
    profiles = [(8, Options(size, 0, 15)), (8, Options(size, 8, 0)), (0, None)]
    for index, (flags, options) in enumerate(profiles):
        legacy, extended = root / f'legacy-{index}', root / f'extended-{index}'
        ingest(api, legacy, changes, flags=flags)
        ingest(api, extended, changes, options=options)
        files = {path.name for path in legacy.iterdir()}
        assert 'graph.ctg' in files and files == {path.name for path in extended.iterdir()}
        for name in files:
            assert (legacy / name).read_bytes() == (extended / name).read_bytes(), name


def smoke(api, root):
    """Publish independent snapshots, update in memory, then requery the old revision."""
    path = 'путь/Caller.cs'.encode()
    caller = b'public static class Caller {\n public static int Route() { return Targets.Left(); }\n}'
    targets = b'''public static class Targets {
    public static int Left() { return 0; }
    public static int Next() { return 1; }
    public static int Overload() { return 2; }
    public static int Overload(int x) { return x; }
}'''
    first, second, third = root / 'first', root / 'second', root / 'third'
    ingest(api, first, [(path, caller), (b'Targets.cs', targets), (b'Empty.cs', b'')])
    key = check(api, first, b'Left', 2)
    edited = caller.replace(b'Left', b'Next')
    ingest(api, second, [(path, edited)], first)
    assert check(api, second, b'Next', 2) == key
    ingest(api, third, [(path, b'\n' + edited), (b'Empty.cs', None)], second)
    assert check(api, third, b'Next', 3) == check(api, first, b'Left', 2)
    # Snapshot-only distribution has to work without the name index or fact cache.
    bare = root / 'bare'
    bare.mkdir()
    shutil.copyfile(first / 'graph.ctg', bare / 'graph.ctg')
    assert check(api, bare, b'Left', 2) == key

    # Removing the only provider keeps an unresolved site on the caller.
    missing = root / 'missing'
    ingest(api, missing, [(b'Targets.cs', None)], second)
    snapshot = Handle()
    assert api.ct_open(bytes(missing), c.byref(snapshot)) == 0
    try:
        site = Site()
        route = find(api, snapshot, b'Route')
        assert api.ct_get_site(snapshot, route, 0, 0, c.byref(site)) == 0
        assert site.target == 0xffffffff and site.name.read().endswith('Next')
    finally:
        api.ct_close(snapshot)
    # CT_SEMANTIC reports hardware evidence without any ABI changes.
    firmware = root / 'firmware'
    ingest(api, firmware, [(b'demo.ino', b'void setup(){pinMode(4, OUTPUT);}')])
    assert api.ct_open(bytes(firmware), c.byref(snapshot)) == 0
    try:
        pin = find(api, snapshot, b'4')
        site = Site()
        assert api.ct_get_site(snapshot, pin, 1, 0, c.byref(site)) == 0
        assert site.reason.read() == 'configures' and site.source == find(api, snapshot, b'setup')
    finally:
        api.ct_close(snapshot)
    # Equal names and signatures in a single CAD file have distinct ordinals.
    repeated = root / 'repeated'
    ingest(api, repeated, [(b'array.scad', b'sphere(10);\n'*2048)])
    assert api.ct_open(bytes(repeated), c.byref(snapshot)) == 0
    try:
        entries = (U32*2048)()
        size = Size()
        assert api.ct_exact(snapshot, b'sphere', entries, 2048, c.byref(size)) == 0
        assert size.value == 2048
        for i in (0, 1025, 2047):
            stable, found = c.create_string_buffer(33), U32()
            assert api.ct_stable_id(snapshot, entries[i], stable) == 0
            assert api.ct_find_stable(snapshot,b'sphere',stable.value,c.byref(found)) == 0
            assert found.value == entries[i]
    finally:
        api.ct_close(snapshot)
    # CT_STRUCTURE implies CT_SEMANTIC and survives a revision transition.
    before, after = root / 'before', root / 'after'
    ingest(api, before, [(b'a.py', b'def f(x):\n    if x: pass')], flags=8)
    ingest(api, after, [(b'a.py', b'def f(x):\n    while x: break')], before)
    assert api.ct_open(bytes(after), c.byref(snapshot)) == 0
    try:
        loop = find(api, snapshot, b'while')
        site = Site()
        assert api.ct_get_site(snapshot, loop, 1, 0, c.byref(site)) == 0
        assert site.reason.read() == 'contains' and site.source == find(api, snapshot, b'f')
    finally:
        api.ct_close(snapshot)
    check_options(api, root)
    print("Python ctypes ABI passed")


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp)
        subprocess.run([sys.argv[1], root / 'база', root / 'loops'], check=True)
        if len(sys.argv) >= 3:
            smoke(load(sys.argv[2]), root)
        if len(sys.argv) == 4:
            subprocess.run(['dotnet', sys.argv[3], str(Path(sys.argv[2]).resolve()),
                            root / 'база'], check=True)
