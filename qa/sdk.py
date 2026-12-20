"""Compile an independent C11 application using only the relocated SDK."""
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile


def check(package, compiler):
    """Load the copied library by a path relative to the application."""
    with tempfile.TemporaryDirectory() as temp:
        root = Path(temp) / 'consumer sdk'
        shutil.copytree(package, root)
        loader = '@loader_path' if sys.platform == 'darwin' else '$ORIGIN'
        subprocess.run([*shlex.split(compiler), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-Iinclude', 'examples/select_blocks.c', '-Llib', '-lcodetree',
                        '-Wl,-rpath,'+loader+'/lib', '-o', 'demo'], cwd=root, check=True)
        output = subprocess.check_output([root/'demo', 'snapshot'], cwd=temp, text=True)
        assert output.splitlines() == ['2:5 structure:foreach', '3:25 structure:lambda'], output
        shared = '-dynamiclib' if sys.platform == 'darwin' else '-shared'
        for plugin in ('steps', 'go_rules'):
            subprocess.run([*shlex.split(compiler), '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-Iinclude', '-fPIC', shared, 'examples/'+plugin+'.c', '-o', plugin+'.so'],
                           cwd=root, check=True)
        for guide in ('extension-tutorial.md', 'extension-agents.md'):
            if not (root / guide).is_file():
                raise FileNotFoundError(guide)
        print('Relocated SDK and tutorial plugins passed')


if __name__ == '__main__':
    check(sys.argv[1], sys.argv[2])
