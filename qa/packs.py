"""Verify explicit packs independently and together against the built-in grammars."""
import json
from pathlib import Path
import sys
import tempfile
from formats import SAMPLE
from stream import invoke


def check(folder, root):
    """Check fallback counts, invalid configurations and exact binary equivalence."""
    src = root/'src'
    fixtures = SAMPLE | {
        'a.ts':'type Token = number;', 'b.tsx':'const View = () => <div/>;',
        'c.js':'class Widget {}', 'd.py':'def run(): pass',
        'e.java':'class Worker {}', 'f.cs':'class Service {}',
        'g.c':'enum Value {A};', 'h.cpp':'struct Shape { int x; };'
    }
    for name,body in fixtures.items():
        path = src/name
        path.parent.mkdir(exist_ok=True,parents=True)
        path.write_text(body)
    lite = folder/'code-tree-local-lite'
    full = folder/'code-tree-local'
    record = invoke(full,src,root/'full')
    assert record['full']==len(fixtures) and not record['syntaxErrors']
    bare = invoke(lite,src,root/'bare')
    assert bare['fallback']==len(fixtures)
    packs = {'web':3,'systems':2,'java':1,'dotnet':1,'python':1,'documents':6,'apple':3}
    args = []
    sizes = {}
    for group,count in packs.items():
        path = folder/'grammars'/(group+'.so')
        sizes[group] = path.stat().st_size
        flag = ['--grammar-pack',path]
        one = invoke(lite,src,root/group,*flag)
        assert (one['full'],one['fallback'],one['syntaxErrors'])==(count,len(fixtures)-count,0),group
        args.extend(flag)
    all_loaded = invoke(lite,src,root/'all',*args)
    assert all_loaded['full']==len(fixtures) and not all_loaded['syntaxErrors']
    for name in ('facts.cti','graph.ctg'):
        assert (root/'all'/name).read_bytes()==(root/'full'/name).read_bytes()
    for invalid in (args[:2]*2,['--grammar-pack',src/'g.c'],['--grammar-pack',root/'missing']):
        invoke(lite,src,root/'failed',*invalid,fail=True)
        assert not (root/'failed').exists()
    invoke(full,src,root/'failed',*args[:2],fail=True)
    return dict(fullBytes=full.stat().st_size,liteBytes=lite.stat().st_size,
                packBytes=sizes,files=len(fixtures),equal=['facts.cti','graph.ctg'])


if __name__=='__main__':
    with tempfile.TemporaryDirectory() as work:
        print(json.dumps(check(Path(sys.argv[1]),Path(work)),indent=2))
