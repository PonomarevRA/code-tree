"""Materialize matched language cohorts from pinned archives without executing source."""
from pathlib import Path, PurePosixPath
import hashlib
import json
import sys
import tarfile

REPOS={
    'kafka':('apache/kafka','985bc99521dd22bbf620591b8db8613c54f596b2',{'.java'}),
    'vscode':('microsoft/vscode','19e0f9e681ecb8e5c09d8784acaa601316ca4571',{'.ts','.tsx','.js','.jsx'}),
    'postgres':('postgres/postgres','5e2f3df49d4298c6097789364a5a53be172f6e85',{'.c','.h'}),
    'runtime':('dotnet/runtime','4d058c24a8d5b7fcf4321b519ef6bdb10095a340',{'.cs'})
}


def prepare(key,archive,root):
    """Match directory pruning and UTF-8 limits in both arms. Never follow archive links."""
    repo,revision,suffixes=REPOS[key]
    root.mkdir(parents=True,exist_ok=False)
    files=size=rejected=0
    digest=hashlib.sha256()
    with tarfile.open(archive,'r|gz') as entries:
        for item in entries:
            path=PurePosixPath(item.name)
            if path.parts[0]!=repo.split('/')[1]+'-'+revision or '..' in path.parts:
                raise ValueError(item.name)
            if not item.isfile() or path.suffix not in suffixes:
                continue
            if any(x.startswith('.') or x in ('bin','obj','out','node_modules','__pycache__','venv')
                   for x in path.parts[1:-1]) or item.size>16<<20:
                rejected+=1
                continue
            raw=entries.extractfile(item).read()
            try:
                raw.decode()
                if b'\x00' in raw:
                    raise ValueError()
            except ValueError:
                rejected+=1
                continue
            rel=Path(*path.parts[1:])
            target=root/rel
            target.parent.mkdir(parents=True,exist_ok=True)
            with target.open('xb') as handle:
                handle.write(raw)
            digest.update(str(rel).encode()+b'\x00'+hashlib.sha256(raw).digest())
            size+=len(raw)
            files+=1
    return dict(repo=repo,revision=revision,suffixes=sorted(suffixes),files=files,bytes=size,
                skipped=rejected,selectedSha256=digest.hexdigest())


if __name__=='__main__':
    key,archive,destination=sys.argv[1:]
    print(json.dumps(prepare(key,archive,Path(destination)),indent=2))
