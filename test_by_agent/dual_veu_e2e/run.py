#!/usr/bin/env python3
"""Generate RV workloads, execute gem5, verify every output and compare times."""
import argparse
import csv
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess

ROOT=Path(__file__).resolve().parents[2]
HERE=Path(__file__).resolve().parent
spec=importlib.util.spec_from_file_location('enc',ROOT/'test_by_agent/rv_veu_e2e/gen_veu_e2e_hex.py')
enc=importlib.util.module_from_spec(spec)
import sys
sys.modules['enc']=enc
spec.loader.exec_module(enc)

def generate(case,op,mode,chunks,cores,layout):
    base=0x20010000
    memory=bytearray(0x18000)
    code=[]
    def emit(word): code.append(word)
    def imm(reg,value): code.extend(enc.emit_load_imm(reg,value))
    selected_core=0
    def select(c):
        nonlocal selected_core
        if c==selected_core:
            return
        imm(5,c); emit(enc.encode_vsetcsr(5,0x108))
        selected_core=c
    def config(c,job):
        select(c)
        for csr,val in [(0x104,mode<<7),(0x105,job[3]*128),(0x106,0xffff),(0x103,job[2])]:
            imm(5,val); emit(enc.encode_vsetcsr(5,csr))
    def start(c,job):
        select(c); imm(6,job[0]); imm(7,job[1])
        emit(enc.encode_vector(0 if op=='vadd' else 20,0,6,7))
    def wait(c):
        select(c)
        loop=len(code)*4
        emit(enc.encode_vgetcsr(8,0x100)); emit(enc.encode_andi(8,8,1))
        emit(enc.encode_bne(8,0,loop-len(code)*4))
    n0=(chunks+1)//2
    def job(c,n):
        offset=0 if c==0 else n0*16
        if layout=='same': return (base+offset,base+0x2000+offset,base+0x4000+offset,n)
        if layout=='ab_y': return (base+offset,base+0x2000+offset,base+0x8000+offset,n)
        bank=base+0x8000+c*0x8000
        return (bank,bank+0x2000,bank+0x4000,n)
    # Partition single-core baseline executes the same two preplaced halves
    # serially: one contiguous VEU instruction cannot span two A/B/Y banks.
    jobs=([job(0,n0),job(1,chunks-n0)] if cores==2 or layout=='partition'
          else [job(0,chunks)])
    bits=8<<mode; width=bits//8; maxval=(1<<bits)-1
    expected=[]
    canonical_a=bytearray();canonical_b=bytearray()
    global_offset=0
    for j,(a,b,y,n) in enumerate(jobs):
        data_a=bytearray(); data_b=bytearray(); data_y=bytearray()
        for k in range(n*16//width):
            av=((global_offset+k)*7)%13+(250 if mode else 1)
            bv=((global_offset+k)*3)%9+(3 if mode else 1)
            value=min(av+bv if op=='vadd' else av*bv,maxval)
            data_a.extend(av.to_bytes(width,'little')); data_b.extend(bv.to_bytes(width,'little'))
            data_y.extend(value.to_bytes(width,'little'))
        canonical_a.extend(data_a);canonical_b.extend(data_b)
        memory[a-base:a-base+len(data_a)]=data_a
        memory[b-base:b-base+len(data_b)]=data_b
        memory[y-base:y-base+len(data_y)]=bytes([0xa5])*len(data_y)
        global_offset+=n*16//width
        expaddr=base+0x6000+j*0x1000
        memory[expaddr-base:expaddr-base+len(data_y)]=data_y
        expected.append((y,expaddr,n*4))
    # Markers delimit actual RV-visible config/start/poll time and validation.
    begin_pc=len(code)*4; emit(enc.encode_addi(25,0,1))
    if cores==2:
        for c,j in enumerate(jobs): config(c,j)
        for c,j in enumerate(jobs): start(c,j)
        for c in range(2): wait(c)
    else:
        for j in jobs: config(0,j); start(0,j); wait(0)
    completion_pc=len(code)*4; emit(enc.encode_addi(26,0,1))
    imm(10,0)
    for y,expaddr,words in expected:
        imm(11,y); imm(12,expaddr); imm(13,words)
        loop=len(code)*4
        emit(enc.encode_lw(14,11,0));emit(enc.encode_lw(15,12,0))
        emit(enc.encode_xor(16,14,15));emit(enc.encode_or(10,10,16))
        emit(enc.encode_addi(11,11,4));emit(enc.encode_addi(12,12,4));emit(enc.encode_addi(13,13,-1))
        emit(enc.encode_bne(13,0,loop-len(code)*4))
    result_pc=len(code)*4;emit(enc.encode_addi(10,10,0));emit(0x00100073)
    assert len(code)*4<=0x4000
    (case/'instr.hex').write_text('\n'.join(f'{word:08x}' for word in code)+'\n')
    (case/'data.bin').write_bytes(memory)
    meta=dict(op=op,mode=mode,chunks=chunks,cores=cores,layout=layout,jobs=jobs,
        begin_pc=begin_pc,completion_pc=completion_pc,result_pc=result_pc,
        input_sha256=hashlib.sha256(canonical_a+canonical_b).hexdigest(),
        baseline='two_serial_preplaced_halves' if cores==1 and layout=='partition' else 'one_long' if cores==1 else 'two_parallel_halves')
    (case/'metadata.json').write_text(json.dumps(meta,indent=2)+'\n')
    return meta

def verify(case,meta):
    log=(case/'run.log').read_text()
    assert 'PipelineMiniCPU completed test' in log and 'panic:' not in log and 'fatal:' not in log,log[-2000:]
    stats={}
    for line in (case/'stats.txt').read_text().splitlines():
        fields=line.split()
        if len(fields)>=2 and fields[0].startswith('system.pipeline.'):
            try: stats[fields[0].split('.')[-1]]=int(float(fields[1]))
            except ValueError: pass
    assert stats['veu_memory_reads']==2*meta['chunks'],stats
    assert stats['veu_memory_writes']==meta['chunks'],stats
    expected_ops=len(meta['jobs'])
    assert stats['veu_operation_start_count']==stats['veu_operation_complete_count']==expected_ops,stats
    retired={}
    for line in (case/'cpu.trace').read_text().splitlines():
        fields=dict(re.findall(r'(\w+)=([^\s]+)',line))
        if fields.get('retire')=='1':
            pc=int(fields['retire_pc'],0)
            if pc in [meta['begin_pc'],meta['completion_pc'],meta['result_pc']]:retired[pc]=fields
    for key in ['begin_pc','completion_pc','result_pc']: assert meta[key] in retired,(key,retired)
    assert int(retired[meta['result_pc']]['wb_data'],0)==0,'RV output comparison failed'
    times=list(csv.DictReader((case/'veu.fabric.csv').open()))
    starts=[int(x['cycle']) for x in times if x['event']=='start']
    dones=[int(x['cycle']) for x in times if x['event']=='done']
    assert len(starts)==len(dones)==expected_ops
    commits=[x for x in times if x['event']=='commit']
    # Accepted memory traffic is globally bank-limited and committed once.
    seen=set(); per_bank=set(); per_cycle={}
    for x in times:
        if x['event']=='request' and x['grant']=='1':
            key=(x['cycle'],x['bank']); assert key not in per_bank;per_bank.add(key)
            key=(x['core'],x['transaction']);assert key not in seen;seen.add(key)
            per_cycle[x['cycle']]=per_cycle.get(x['cycle'],0)+1
    assert len(commits)==len(seen)==3*meta['chunks']
    expected_reads=set(); expected_writes=set()
    for a,b,y,n in meta['jobs']:
        for q in range(n):
            expected_reads.update([a+16*q,b+16*q]);expected_writes.add(y+16*q)
    actual_reads=[int(x['address']) for x in commits if x['write']=='0']
    actual_writes=[int(x['address']) for x in commits if x['write']=='1']
    assert len(actual_reads)==len(set(actual_reads)) and set(actual_reads)==expected_reads
    assert len(actual_writes)==len(set(actual_writes)) and set(actual_writes)==expected_writes
    for c in range(meta['cores']):
        events=[x for x in times if int(x['core'])==c]
        finished=[int(x['cycle']) for x in events if x['event']=='done']
        last_write=max(int(x['cycle']) for x in events if x['event']=='commit' and x['write']=='1')
        assert last_write<=max(finished)

    assert max(int(x['cycle']) for x in commits if x['write']=='1')<=max(dones)
    end_to_end=int(retired[meta['completion_pc']]['cpu_cycle'])-int(retired[meta['begin_pc']]['cpu_cycle'])
    return dict(**meta,status='PASS',cpu_config_start_poll_cycles=end_to_end,
        veu_first_start_to_last_done=max(dones)-min(starts),
        veu_operation_cycles=[b-a for a,b in zip(starts,dones)],
        first_start=starts[0],last_done=max(dones),program_cycles=stats['cycle_count'],
        reads=stats['veu_memory_reads'],writes=stats['veu_memory_writes'],
        denied_requests=sum(x['event']=='request' and x['grant']=='0' for x in times),
        parallel_cycles=sum(n==2 for n in per_cycle.values()))

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--smoke',action='store_true')
    args=parser.parse_args()
    out=HERE/('smoke' if args.smoke else 'runs');out.mkdir(exist_ok=True)
    rows=[]
    for op in ['vadd','vmul']:
      for mode in ([0] if args.smoke else [0,1]):
       for chunks in ([8] if args.smoke else [8,32,128,256]):
        for layout in ['same','ab_y','partition']:
         for cores in [1,2]:
            name=f'{op}_m{mode}_q{chunks}_{layout}_n{cores}'
            case=out/name;case.mkdir(exist_ok=True)
            meta=generate(case,op,mode,chunks,cores,layout)
            cmd=[str(ROOT/'build/RISCV/gem5.opt'),'-d',str(case),str(ROOT/'configs/brs/run_pipeline_mini.py'),
                '--mem-system','rtl-npu-lpnpu-mikui-decompress-dma','--veu-model','timing',
                '--veu-bank-fabric','--veu-count',str(cores),
                '--veu-execute-latency','3' if op=='vmul' else '1','--veu-execute-ii','2',
                '--veu-finish-cycles','3','--veu-cycle-trace',str(case/'veu'),
                '--program-file',str(case/'instr.hex'),'--dmem-image',str(case/'data.bin'),
                '--cycle-trace',str(case/'cpu.trace'),'--cycle-trace-compact','--quiet-cycle-console',
                '--no-icache','--terminate-on-ebreak','--max-cycles','200000']
            with (case/'run.log').open('w') as log:
                p=subprocess.run(cmd,cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,timeout=90)
            assert p.returncode==0,(name,(case/'run.log').read_text()[-3000:])
            row=verify(case,meta);rows.append(row)
            (out/'raw.json').write_text(json.dumps(rows,indent=2)+'\n')
            print(name,'PASS',row['cpu_config_start_poll_cycles'],row['veu_first_start_to_last_done'],flush=True)
    comparisons=[]
    for one in rows:
        if one['cores']!=1:continue
        two=next(x for x in rows if x['cores']==2 and all(x[k]==one[k] for k in ['op','mode','chunks','layout']))
        assert one['input_sha256']==two['input_sha256']
        comparisons.append(dict(op=one['op'],element_bits=8<<one['mode'],bytes_per_input=one['chunks']*16,
            layout=one['layout'],baseline=one['baseline'],
            single_e2e=one['cpu_config_start_poll_cycles'],dual_e2e=two['cpu_config_start_poll_cycles'],
            e2e_speedup=one['cpu_config_start_poll_cycles']/two['cpu_config_start_poll_cycles'],
            single_veu=one['veu_first_start_to_last_done'],dual_veu=two['veu_first_start_to_last_done'],
            single_program_cycles=one['program_cycles'],dual_program_cycles=two['program_cycles']))
    with (out/'comparisons.csv').open('w',newline='') as f:
        w=csv.DictWriter(f,fieldnames=list(comparisons[0]));w.writeheader();w.writerows(comparisons)
    (out/'provenance.json').write_text(json.dumps(dict(cases=len(rows),all_pass=True,
        binary_sha256=hashlib.sha256((ROOT/'build/RISCV/gem5.opt').read_bytes()).hexdigest(),
        source_sha256={str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in [
            ROOT/'src/brs/veu/dual_timing_veu.cc',ROOT/'src/brs/veu/dual_timing_veu.hh',
            ROOT/'src/brs/veu/timing_veu.cc',ROOT/'src/brs/veu/timing_veu.hh',
            ROOT/'src/brs/pipeline_mini_cpu.cc',ROOT/'configs/brs/run_pipeline_mini.py',Path(__file__).resolve()]},
        execution='Actual gem5 PipelineMiniCPU RV instructions + selected TimingVeu instances + shared three-bank study fabric',
        excluded='SRAM data preload, SAU/DMA traffic; program validation measured separately from config/start/poll'),indent=2)+'\n')
    print('ALL',len(rows),'gem5 E2E cases PASS',flush=True)

if __name__=='__main__':main()
