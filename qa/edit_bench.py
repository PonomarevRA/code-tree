"""Compare prepared streams with live local sessions. Use only private benchmark copies."""
from pathlib import Path
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from edit_corpus import REPOS
cases = {
 'kafka':('clients/src/main/java/org/apache/kafka/common/utils/Utils.java','return utf8(buffer, 0, length);','return utf8(buffer, 1, length);'),
 'vscode':('src/vs/base/common/arrays.ts','return binarySearch2(array.length,','return binarySearch2(array.length-1,'),
 'postgres':('src/backend/utils/adt/bool.c','strlen(value), result);','strlen(value)+1, result);'),
 'runtime':('src/libraries/System.Private.CoreLib/src/System/Math.cs','value = (short)-value;', 'value = (short)+value;'),
}


def digest(path):
    """Hash a snapshot or executable without retaining it."""
    with path.open('rb') as source:
        return hashlib.file_digest(source,'sha256').hexdigest()


def wait(child):
    """Measure individual CLI high water marks rather than the sender process."""
    _,status,usage=os.wait4(child.pid,0)
    child.returncode=os.waitstatus_to_exitcode(status)
    if child.returncode:
        raise RuntimeError((child.args,child.returncode))
    return usage.ru_maxrss*(1 if sys.platform=='darwin' else 1024)


def native(binary,commands,source):
    """Time a process reading preframed bytes on stdin through snapshot completion."""
    with source.open('rb') as data, tempfile.TemporaryFile() as output:
        start=time.monotonic_ns()
        with subprocess.Popen([binary,*commands],stdin=data,stdout=output) as child:
            rss=wait(child)
        elapsed=time.monotonic_ns()-start
        output.seek(0)
        return dict(wallNs=elapsed,peakBytes=rss,result=json.load(output))


def prepare(path,root,files):
    """Create CTSTREAM1 in deterministic order with exactly the on-disk corpus bytes."""
    with path.open('wb') as handle:
        handle.write(b'CTSTREAM1\n')
        for name in files:
            blob=(root/name).read_bytes()
            key=str(name).encode()
            handle.write(f'PUT {len(key)} {len(blob)}\n'.encode())
            handle.write(key)
            handle.write(blob)
        handle.write(b'END\n')


def local(child,cmd=None):
    """Measure session creation separately from each subsequent immutable revision."""
    start=time.monotonic_ns()
    if cmd:
        print(cmd,file=child.stdin,flush=True)
    info=json.loads(child.stdout.readline())
    if 'error' in info:
        raise ValueError(info)
    return dict(wallNs=time.monotonic_ns()-start,result=info)


def compare(binary,work,source,key):
    """Alter one method on a temporary copy, then undo it with the cache warm."""
    root=work/'input'
    shutil.copytree(source,root)
    name,before,after=cases[key]
    target=root/name
    raw=target.read_bytes()
    edited=raw.replace(before.encode(),after.encode(),1)
    if raw==edited:
        raise ValueError('site not found')
    all_files=sorted(str(p.relative_to(root)) for p in root.rglob('*') if p.is_file())
    prepare(work/'all',root,all_files)
    prepare(work/'back',root,[name])
    target.write_bytes(edited)
    prepare(work/'edit',root,[name])
    target.write_bytes(raw)
    cli=binary/'code-tree'
    full=binary/'code-tree-local'
    result={'path':name,'before':before,'after':after,'versions':{p.name:digest(p) for p in (cli,full)}}
    stream=result['stream']={}
    stream['initial']=native(cli,['stream',work/'a','--semantic','--index'],work/'all')
    stream['edit']=native(cli,['update',work/'a',work/'b'],work/'edit')
    stream['restore']=native(cli,['update',work/'b',work/'c'],work/'back')
    live=result['local']={}
    start=time.monotonic_ns()
    with subprocess.Popen([full,root,work/'x','--session'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True) as child:
        try:
            live['initial']=local(child)
            live['initial']['wallNs']=time.monotonic_ns()-start
            live['unchanged']=local(child,'refresh '+str(work/'nochange'))
            target.write_bytes(edited)
            live['edit']=local(child,'refresh '+str(work/'y'))
            target.write_bytes(raw)
            live['restore']=local(child,'refresh '+str(work/'z'))
            live['rescan']=local(child,'rescan '+str(work/'forced'))
        finally:
            if child.poll() is None:
                print('quit',file=child.stdin,flush=True)
                live['peakBytes']=wait(child)
    for label,arm,out,back in [('native',stream,'a','c'),('local',live,'x','z')]:
        for file in ('graph.ctg','facts.cti'):
            initial=work/out/file
            arm[file]=initial.stat().st_size
            if digest(initial)!=digest(work/back/file):
                raise AssertionError((key,label,file,'restore differs from cold'))
    for phase,paths in [('initial','ax'),('edit','by')]:
        for out in paths:
            with (work/'sites').open('wb') as sink:
                subprocess.run([binary/'edit-calls',work/out],stdout=sink,check=True)
            signature=digest(work/'sites')
            if out==paths[0]:
                with (work/'sites').open('rb') as sites:
                    result[phase+'Calls']=sum(1 for _ in sites)
                result[phase+'Sha256']=signature
            elif result[phase+'Sha256']!=signature:
                raise AssertionError((key,phase,'call sites differ'))
    for phase in ('initial','edit','restore'):
        first=stream[phase]['result']
        second=live[phase]['result']
        if first.get('snapshot',first)['manifestFnv64']!=second['snapshot']['manifestFnv64']:
            raise AssertionError((key,phase,'input differs'))
        if phase!='initial' and (first['parsed'],second['parsed'],second['filesRead'],second['walked'])!=(1,1,1,False):
            raise AssertionError((key,phase,'nonselective edit'))
    if live['restore']['result']['methodsAnalyzed']!=1 or not live['restore']['result']['methodsReused']:
        raise AssertionError((key,'no method reuse'))
    if key=='runtime':
        # Measure an otherwise identical session with native-only handling for very large files.
        capped=result['limited']=native(full,[root,work/'cap','--session','--max-tree-mib','1'],Path(os.devnull))
        with (work/'sites').open('wb') as sink:
            subprocess.run([binary/'edit-calls',work/'cap'],stdout=sink,check=True)
        if digest(work/'sites')!=result['initialSha256']:
            raise AssertionError('limited mode calls changed')
        capped['graph.ctg']=(work/'cap'/'graph.ctg').stat().st_size
    return result


if __name__=='__main__':
    binary,inputs,report=map(Path,sys.argv[1:4])
    report.mkdir(exist_ok=True,parents=True)
    for key in sys.argv[4:] or REPOS:
        print('start',key,flush=True)
        with tempfile.TemporaryDirectory() as tmp:
            data=compare(binary,Path(tmp),inputs/key,key)
            data['corpus']=json.loads((inputs.parent/(key+'.json')).read_text())
            (report/(key+'.json')).write_text(json.dumps(data,indent=2)+'\n')
            print('done',key,data['initialCalls'],data['local']['restore']['result']['methodsReused'],flush=True)
