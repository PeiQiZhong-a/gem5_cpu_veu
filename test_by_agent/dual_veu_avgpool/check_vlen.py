#!/usr/bin/env python3
"""Show why the source's once-only VLEN setup needs adaptation to this model."""
import json,subprocess
from run import HERE,ROOT,generate,verify
out=HERE/'vlen_check';out.mkdir(exist_ok=True);results=[]
for reload in [False,True]:
    case=out/('reload' if reload else 'once');case.mkdir(exist_ok=True)
    meta=generate(case,2,4,8,1,'partition','edges',reload=reload)
    template=json.loads((HERE/'smoke/c2_h4_w8_edges_partition_n1/command.json').read_text())
    template[template.index('-d')+1]=str(case)
    for flag,filename in [('--veu-cycle-trace','veu'),('--program-file','instr.hex'),('--dmem-image','data.bin'),('--cycle-trace','cpu.trace')]:template[template.index(flag)+1]=str(case/filename)
    (case/'command.json').write_text(json.dumps(template,indent=2)+'\n')
    with (case/'run.log').open('w') as f:r=subprocess.run(template,cwd=ROOT,stdout=f,stderr=subprocess.STDOUT,timeout=60)
    assert r.returncode==0
    try:result=verify(case,meta)
    except AssertionError as e:
        assert not reload and str(e)=='Final output mismatch',e
        result=dict(case='once',status='EXPECTED_NUMERIC_FAILURE',reason='VLEN consumed after first VREDSUM; later zero-length operations do not calculate subsequent windows')
    else:assert reload
    results.append(result);print(case.name,result['status'],flush=True)
(out/'results.json').write_text(json.dumps(results,indent=2)+'\n')
