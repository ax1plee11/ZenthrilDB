from pathlib import Path
import tempfile,subprocess,random,json
import sys
exe=Path(sys.argv[1]).resolve(strict=True)
if not __debug__: raise RuntimeError('Run without -O')
d=Path(tempfile.mkdtemp(prefix='audit16-kv-'))
db=d/'sample.zdb'
def run(cmd,*args,code=0):
 r=subprocess.run([exe,cmd,db,*args],capture_output=True,text=True)
 assert r.returncode==code,(cmd,r.returncode,r.stderr)
 return r.stdout.strip()
run('create')
run('create-table','t')
rng=random.Random(1612)
ref={}
for i in range(60):
 k='key'+str(rng.randrange(12))
 if rng.randrange(3):
  v=rng.randbytes(rng.choice([0,8,64,2048])).hex()
  run('put','t',k,v or '-')
  ref[k]=v
 else:
  run('erase','t',k,code=0 if k in ref else 3)
  ref.pop(k,None)
 if i%10==9:
  run('checkpoint')
  rows=[json.loads(x) for x in run('scan','t').splitlines()]
  assert len(rows)==len(ref) and {bytes.fromhex(x['key_hex']).decode():x['value_hex'] for x in rows}==ref
print('60 ops, 6 scans',run('check'))
