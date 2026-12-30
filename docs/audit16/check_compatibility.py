from pathlib import Path
import tempfile,subprocess,hashlib,os
import sys
up, local = [Path(arg).resolve(strict=True) for arg in sys.argv[1:]]
failed = False
work=Path(tempfile.mkdtemp(prefix='zdb-cross-'))
print(work)
def call(binary,cmd,*args,ok=True):
 r=subprocess.run([binary,cmd,db,*args],capture_output=True,text=True)
 if ok and r.returncode: raise RuntimeError(r.stderr)
 return r
def hashes():
 return [hashlib.sha256(p.read_bytes()).hexdigest() for p in (db,db.with_suffix('.wal'))]
for case,writer,reader in [('main-legacy',up,local),('main-index',up,local),('local',local,up)]:
 db=work/(case+'.zdb')
 call(writer,'create')
 call(writer,'create-table','t')
 if case=='main-index': call(writer,'create-index','t')
 call(writer,'put','t','k','0102')
 if call(writer,'get','t','k').stdout.strip()!='0102': raise RuntimeError('Source read failed')
 before=hashes()
 r=call(reader,'get','t','k',ok=False)
 failed |= r.returncode != 0 or r.stdout.strip() != '0102' or before != hashes()
 print(case,r.returncode,r.stdout.strip(),r.stderr.strip(),'unchanged',before==hashes())
 if call(writer,'get','t','k').stdout.strip()!='0102': raise RuntimeError('Source read failed')
 if case=='main-legacy' and r.returncode==0:
  call(reader,'put','t','k2','03')
  r=call(writer,'get','t','k',ok=False)
  print('after insertion',r.returncode,r.stdout.strip(),r.stderr.strip())
  failed |= r.returncode != 0 or r.stdout.strip() != '0102'
sys.exit(int(failed))
