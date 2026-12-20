"""Assemble a native host distribution with an explicit file list and checksums."""
import gzip
from hashlib import sha256
import io
from pathlib import Path
import platform
import sys
import tarfile
import tempfile

from release import VERSION
from stream import invoke


def artifacts(root, library, extras):
    """Require matching CLI versions and keep all Tree-sitter notices with the binaries."""
    files = {'README.md': Path('docs/first-release.md')}
    for name in ('code-tree', 'code-tree-local', 'code-tree-local-lite'):
        cli = root / name
        if invoke(cli, '--version') != VERSION:
            raise ValueError(f'wrong version in {cli}')
        files[name] = cli
    for name in ['code-tree-local.NOTICES.txt', 'code-tree-local-lite.NOTICES.txt',
                 'grammars/NOTICES.txt', 'sdk/README.md', 'sdk/include/code_tree.h',
                 'sdk/lib/' + library, *extras]:
        if Path(name).is_absolute() or '..' in Path(name).parts:
            raise ValueError('package paths must be relative')
        files[name] = root / name
    return files


def add(archive, path, content, executable=False):
    """Keep local paths, ownership and build timestamps out of tar headers."""
    info = tarfile.TarInfo(path)
    info.mode = 0o755 if executable else 0o644
    info.size = len(content)
    archive.addfile(info, io.BytesIO(content))


def package(root, files):
    """Publish only after reading every artifact and closing the compressed stream."""
    host = platform.system().lower() + '-' + platform.machine()
    name = f"code-tree-{VERSION['version']}-{host}"
    target = root / (name + '.tar.gz')
    checks = []
    with tempfile.TemporaryDirectory(dir=root) as temp:
        output = Path(temp) / target.name
        with gzip.GzipFile(output, 'wb', mtime=0) as stream:
            with tarfile.open(mode='w|', fileobj=stream) as archive:
                for relative, path in sorted(files.items()):
                    if path.is_symlink() or not path.is_file():
                        raise ValueError(f'expected a regular file at {path}')
                    content = path.read_bytes()
                    checks.append(f'{sha256(content).hexdigest()}  {relative}\n')
                    add(archive, name + '/' + relative, content, bool(path.stat().st_mode & 0o111))
                add(archive, name + '/SHA256SUMS', ''.join(checks).encode())
        output.replace(target)
    print(f'{sha256(target.read_bytes()).hexdigest()}  {target}')


if __name__ == '__main__':
    directory = Path(sys.argv[1])
    package(directory, artifacts(directory, sys.argv[2], sys.argv[3:]))
