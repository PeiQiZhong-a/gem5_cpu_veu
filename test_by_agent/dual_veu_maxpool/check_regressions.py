#!/usr/bin/env python3
"""Exercise the serial-phase contract and prior VADD/VMUL benchmarks."""
import importlib.util, json, subprocess, sys
from pathlib import Path
from run import ROOT, HERE, enc
spec=importlib.util.spec_from_file_location('prior_dual',ROOT/'test_by_agent/dual_veu_e2e/run.py')
prior=importlib.util.module_from_spec(spec);spec.loader.exec_module(prior)
out=HERE/'regressions';out.mkdir(exist_ok=True)

def command(case,cores):
    return [str(ROOT/'build/RISCV/gem5.opt'),'-d',str(case),str(ROOT/'configs/brs/run_pipeline_mini.py'),
        '--mem-system','rtl-npu-lpnpu-mikui-decompress-dma','--veu-model','timing','--veu-bank-fabric','--veu-count',str(cores),
        '--veu-execute-latency','1','--veu-execute-ii','2','--veu-finish-cycles','3','--veu-cycle-trace',str(case/'veu'),
        '--program-file',str(case/'instr.hex'),'--dmem-image',str(case/'data.bin'),'--cycle-trace',str(case/'cpu.trace'),
        '--cycle-trace-compact','--quiet-cycle-console','--no-icache','--terminate-on-ebreak','--max-cycles','200000']
results=[]
for op in ['vadd','vmul']:
 for layout in ['same','ab_y','partition']:
  for cores in [1,2]:
    case=out/f'{op}_{layout}_n{cores}';case.mkdir(exist_ok=True)
    meta=prior.generate(case,op,0,128,cores,layout)
    cmd=command(case,cores)
    cmd[cmd.index('--veu-execute-latency')+1]='3' if op=='vmul' else '1'
    with (case/'run.log').open('w') as f:p=subprocess.run(cmd,cwd=ROOT,stdout=f,stderr=subprocess.STDOUT,timeout=60)
    assert p.returncode==0,(case,p.returncode)
    result=prior.verify(case,meta);results.append(result)
    print(case.name,'PASS',result['cpu_config_start_poll_cycles'],flush=True)

# Take the first real SAU tile setup from the verified complete firmware.
source=HERE/'smoke/c1_h32_w32_same_n1'
words=[int(w,16) for w in (source/'instr.hex').read_text().splitlines()]
first=next(i for i,w in enumerate(words) if w&0xfe00707f==0x0000106b)
last=next(i for i,w in enumerate(words[first:],first) if w&0xfe00707f==0x1200106b)
sau_setup=words[first:last+1]

def start_veu():
    code=[]
    for csr,value in [(0x104,0x700),(0x105,4096*8),(0x106,0xffff),(0x103,0x20018000)]:
        code.extend(enc.emit_load_imm(5,value));code.append(enc.encode_vsetcsr(5,csr))
    code.extend(enc.emit_load_imm(6,0x20010000));code.extend(enc.emit_load_imm(7,0x20012000))
    code.append(enc.encode_vector(3,0,6,7))
    return code
for direction,code in [('sau_then_veu',sau_setup+start_veu()),('veu_then_sau',start_veu()+sau_setup)]:
    case=out/direction;case.mkdir(exist_ok=True)
    code+=[enc.encode_addi(0,0,0)]*128+[0x00100073]
    (case/'instr.hex').write_text('\n'.join(f'{w:08x}' for w in code)+'\n')
    (case/'data.bin').write_bytes((source/'data.bin').read_bytes())
    with (case/'run.log').open('w') as f:p=subprocess.run(command(case,2),cwd=ROOT,stdout=f,stderr=subprocess.STDOUT,timeout=60)
    assert p.returncode!=0 and 'Overlapping SAU/VEU operation is unsupported' in (case/'run.log').read_text(),direction
    print(direction,'EXPECTED_REJECTION_PASS',flush=True)
    results.append(dict(case=direction,status='EXPECTED_REJECTION_PASS'))
(out/'results.json').write_text(json.dumps(results,indent=2)+'\n')
