#!/usr/bin/env python3
"""Full RV-driven signed-int8 2x2/stride2 maxpool: VMAX/SAU/VMAX/SAU.
Uses 16x16 identity GEMM tiles for the current Mikui SAU, not host transpose.
"""
import argparse, csv, hashlib, importlib.util, json, re, subprocess, sys
from pathlib import Path
HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[1]
spec=importlib.util.spec_from_file_location('maxpool_enc',ROOT/'test_by_agent/rv_veu_e2e/gen_veu_e2e_hex.py')
enc=importlib.util.module_from_spec(spec);sys.modules[spec.name]=enc;spec.loader.exec_module(enc)
BASE=0x20010000

def generate(case,C,M,K,cores,layout):
    assert M%32==K%32==0 and C*M*K<=8192
    # Identical buffers for single/double; each region is disjoint/aligned.
    if layout=='same': bases=[BASE+x for x in [0,0x2000,0x4000,0x5000,0x6000]]
    else: bases=[BASE,BASE+0x8000,BASE+0x4000,BASE+0xc000,BASE+0x10000]
    src,t1,t1T,t2,out=bases
    identity=BASE+0x17000;ref=BASE+0x14000
    sizes=[C*M*K,C*M*K//2,C*M*K//2,C*M*K//4,C*M*K//4]
    assert all(b+n<=BASE+0x18000 for b,n in zip(bases,sizes))
    assert all(a+n<=b or b+m<=a for i,(a,n) in enumerate(zip(bases,sizes)) for b,m in list(zip(bases,sizes))[i+1:])
    memory=bytearray(0x18000)
    data=bytes(((i*37+i//7*13)%256) for i in range(C*M*K))
    memory[src-BASE:src-BASE+len(data)]=data
    for b,n in zip(bases[1:],sizes[1:]):memory[b-BASE:b-BASE+n]=b'\xa5'*n
    memory[identity-BASE:identity-BASE+256]=bytes(int(i//16==i%16) for i in range(256))
    signed=lambda v:v if v<128 else v-256
    expected=bytes(max(signed(data[c*M*K+(2*y+dy)*K+2*x+dx]) for dy in range(2) for dx in range(2))&255
                   for c in range(C) for y in range(M//2) for x in range(K//2))
    vertical=bytes(max(signed(data[c*M*K+(2*y+dy)*K+x]) for dy in range(2))&255
                   for c in range(C) for y in range(M//2) for x in range(K))
    transpose1=bytes(vertical[c*M*K//2+y*K+x] for c in range(C) for x in range(K) for y in range(M//2))
    horizontal=bytes(expected[c*M*K//4+y*(K//2)+x] for c in range(C) for x in range(K//2) for y in range(M//2))
    refs=[];refcursor=ref
    for address,reference in zip(bases[1:],[vertical,transpose1,horizontal,expected]):
        memory[refcursor-BASE:refcursor-BASE+len(reference)]=reference
        refs.append([address,refcursor,len(reference)])
        refcursor+=len(reference)
    assert refcursor<=identity
    code=[];markers={};selected=0;jobs=[];tiles=[]
    def emit(w):code.append(w)
    def imm(r,v):code.extend(enc.emit_load_imm(r,v))
    def marker(name,r):markers[name]=len(code)*4;emit(enc.encode_addi(r,0,1))
    def select(c):
        nonlocal selected
        if c!=selected:imm(5,c);emit(enc.encode_vsetcsr(5,0x108));selected=c
    def wait(c):
        select(c);loop=len(code)*4
        emit(enc.encode_vgetcsr(8,0x100));emit(enc.encode_andi(8,8,1));emit(enc.encode_bne(8,0,loop-len(code)*4))
    def vmax_phase(a,y,rows,cols):
        pending=[]
        for c in range(C):
            for row in range(0,rows,2):pending.append((a+c*rows*cols+row*cols,a+c*rows*cols+(row+1)*cols,y+c*rows*cols//2+row//2*cols,cols))
        # Both baselines configure common state once per phase, then issue
        # equally sized row jobs. Configure both outputs before either start.
        for core in range(cores):
            select(core)
            for csr,v in [(0x104,0x700),(0x106,0xffff)]:
                imm(5,v);emit(enc.encode_vsetcsr(5,csr))
        for i in range(0,len(pending),cores):
            group=pending[i:i+cores]
            for core,j in enumerate(group):
                select(core)
                # VLEN is consumed by each operation and must be reloaded.
                imm(5,8*cols);emit(enc.encode_vsetcsr(5,0x105))
                imm(5,j[2]);emit(enc.encode_vsetcsr(5,0x103))
            for core,j in enumerate(group):
                select(core);imm(6,j[0]);imm(7,j[1]);emit(enc.encode_vector(3,0,6,7))
                jobs.append([core,*j])
            for core in range(len(group)):wait(core)
    def sau(index,lo,hi):
        imm(6,lo);imm(7,hi);emit((index<<25)|(7<<20)|(6<<15)|(1<<12)|0x6b)
    def sau_wait():
        loop=len(code)*4
        emit((10<<25)|(1<<12)|(8<<7)|0x6b) # MGETINS4LSB
        imm(9,0x80000000)
        emit((9<<20)|(8<<15)|(7<<12)|(8<<7)|0x33) # AND
        emit(enc.encode_bne(8,0,loop-len(code)*4))
    def transpose(a,y,rows,cols):
        assert rows%16==cols%16==0
        for c in range(C):
            for row in range(0,rows,16):
                for col in range(0,cols,16):
                    ra=a+c*rows*cols+row*cols+col
                    wa=y+c*rows*cols+col*rows+row
                    # Match Mikui ordering using Atbd + Ctrans.
                    # Tile strides are in 16-byte units; identity row stride is 1.
                    sau(0,0,0x81)
                    sau(3,1|((cols//16)<<8)|((rows//16)<<16),1|(0<<8)|(1<<16))
                    sau(6,identity&0xfffff,ra&0xfffff)
                    sau(9,1|((wa&0xfffff)<<9),(1<<22)|(1<<24))
                    sau_wait();tiles.append([ra,wa,rows,cols])
    marker('begin',25)
    vmax_phase(src,t1,M,K);marker('vertical_done',24)
    transpose(t1,t1T,M//2,K);marker('transpose1_done',23)
    vmax_phase(t1T,t2,K,M//2);marker('horizontal_done',22)
    transpose(t2,out,K//2,M//2);marker('complete',26)
    imm(10,0)
    for actual,reference,nbytes in refs:
        imm(11,actual);imm(12,reference);imm(13,nbytes//4)
        loop=len(code)*4
        emit(enc.encode_lw(14,11,0));emit(enc.encode_lw(15,12,0));emit(enc.encode_xor(16,14,15));emit(enc.encode_or(10,10,16))
        emit(enc.encode_addi(11,11,4));emit(enc.encode_addi(12,12,4));emit(enc.encode_addi(13,13,-1));emit(enc.encode_bne(13,0,loop-len(code)*4))
    markers['check']=len(code)*4;emit(enc.encode_addi(10,10,0));emit(0x00100073)
    assert len(code)*4<=0x4000,(C,M,K,len(code)*4)
    meta=dict(C=C,M=M,K=K,cores=cores,layout=layout,bases=bases,sizes=sizes,markers=markers,jobs=jobs,tiles=tiles,refs=refs,
              input_sha256=hashlib.sha256(data).hexdigest(),output_sha256=hashlib.sha256(expected).hexdigest(),code_bytes=len(code)*4)
    (case/'instr.hex').write_text('\n'.join(f'{w:08x}' for w in code)+'\n');(case/'data.bin').write_bytes(memory)
    (case/'metadata.json').write_text(json.dumps(meta,indent=2)+'\n')
    return meta

def verify(case,meta):
    log=(case/'run.log').read_text()
    assert 'PipelineMiniCPU completed test' in log and 'fatal:' not in log and 'panic:' not in log,log[-2500:]
    retired={};sau_reads=sau_writes=0
    for line in (case/'cpu.trace').read_text().splitlines():
        f=dict(re.findall(r'(\w+)=([^\s]+)',line))
        if f.get('retire')=='1' and int(f['retire_pc'],0) in meta['markers'].values():retired[int(f['retire_pc'],0)]=f
        assert f.get('sau_sram_drop')!='1',line
        if f.get('sau_sram_req')=='1':
            if int(f['sau_sram_wstrb'],0):sau_writes+=1
            else:sau_reads+=1
    assert all(pc in retired for pc in meta['markers'].values()),retired
    assert int(retired[meta['markers']['check']]['wb_data'],0)==0,'RV full maxpool output mismatch'
    stats={}
    for line in (case/'stats.txt').read_text().splitlines():
        f=line.split()
        if len(f)>=2:
            try:stats[f[0]]=int(float(f[1]))
            except ValueError:pass
    assert stats['system.pipeline.veu_operation_start_count']==stats['system.pipeline.veu_operation_complete_count']==len(meta['jobs'])
    total_chunks=sum(j[4]//16 for j in meta['jobs'])
    assert stats['system.pipeline.veu_memory_reads']==2*total_chunks
    assert stats['system.pipeline.veu_memory_writes']==total_chunks
    for key in ['acceptedCommands','completedCommands']:
        assert stats['system.mikui_sau.mikuiSau.'+key]==len(meta['tiles']),(key,stats)
    for key in ['timingErrors','earlyResponseErrors','missingResponseErrors','illegalWriteMaskErrors','illegalConfigurationErrors','transposerErrors']:
        assert stats['system.mikui_sau.mikuiSau.'+key]==0,(key,stats)
    events=list(csv.DictReader((case/'veu.fabric.csv').open()))
    active=set();last_cycle=0;overlap_cycles=0;bank_cycles={};denied=0
    for event in events:
        cycle=int(event['cycle'])
        if len(active)==2:overlap_cycles+=cycle-last_cycle
        last_cycle=cycle
        if event['event']=='start':
            assert event['core'] not in active
            active.add(event['core'])
        elif event['event']=='done':
            assert event['core'] in active
            active.remove(event['core'])
        elif event['event']=='request':
            if event['grant']=='1':
                key=(cycle,event['bank']);assert key not in bank_cycles
                bank_cycles[key]=1
            else:denied+=1
    assert not active
    served={}
    for cycle,bank in bank_cycles:served[cycle]=served.get(cycle,0)+1
    cycles={k:int(retired[pc]['cpu_cycle']) for k,pc in meta['markers'].items()}
    order=['begin','vertical_done','transpose1_done','horizontal_done','complete']
    phases={b:cycles[b]-cycles[a] for a,b in zip(order,order[1:])}
    return dict(**meta,status='PASS',e2e_cycles=cycles['complete']-cycles['begin'],phases=phases,
                sau_reads=sau_reads,sau_writes=sau_writes,veu_chunks=total_chunks,overlap_cycles=overlap_cycles,
                parallel_bank_cycles=sum(n==2 for n in served.values()),denied_requests=denied)

def main():
    p=argparse.ArgumentParser();p.add_argument('--smoke',action='store_true');p.add_argument('--generate-only',action='store_true');args=p.parse_args()
    out=HERE/('smoke' if args.smoke else 'runs');out.mkdir(exist_ok=True);results=[]
    shapes=[(1,32,32)] if args.smoke else [(1,32,32),(1,32,64),(1,64,32),(1,64,64),(2,32,32),(1,32,256),(1,256,32),(1,64,128),(2,64,64)]
    for C,M,K in shapes:
      for layout in ['same','separated']:
       for cores in [1,2]:
        name=f'c{C}_h{M}_w{K}_{layout}_n{cores}';case=out/name;case.mkdir(exist_ok=True)
        meta=generate(case,C,M,K,cores,layout)
        if args.generate_only:continue
        cmd=[str(ROOT/'build/RISCV/gem5.opt'),'-d',str(case),str(ROOT/'configs/brs/run_pipeline_mini.py'),
             '--mem-system','rtl-npu-lpnpu-mikui-decompress-dma','--veu-model','timing','--veu-bank-fabric','--veu-count',str(cores),
             '--veu-execute-latency','1','--veu-execute-ii','2','--veu-finish-cycles','3','--veu-cycle-trace',str(case/'veu'),
             '--program-file',str(case/'instr.hex'),'--dmem-image',str(case/'data.bin'),'--cycle-trace',str(case/'cpu.trace'),
             '--cycle-trace-compact','--quiet-cycle-console','--sau-cycle-trace',str(case/'sau.csv'),
             '--sau-output-trace',str(case/'sau_output.csv'),'--no-icache','--terminate-on-ebreak','--max-cycles','1000000']
        (case/'command.json').write_text(json.dumps(cmd,indent=2)+'\n')
        with (case/'run.log').open('w') as log:r=subprocess.run(cmd,cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,timeout=120)
        assert r.returncode==0,(name,(case/'run.log').read_text()[-3000:])
        row=verify(case,meta);results.append(row);(out/'raw.json').write_text(json.dumps(results,indent=2)+'\n')
        print(name,'PASS',row['e2e_cycles'],row['phases'],flush=True)
    comparisons=[]
    for a in results:
        if a['cores']!=1:continue
        b=next(b for b in results if b['cores']==2 and all(b[k]==a[k] for k in ['C','M','K','layout']))
        assert a['input_sha256']==b['input_sha256'] and a['bases']==b['bases']
        comparisons.append(dict(C=a['C'],M=a['M'],K=a['K'],layout=a['layout'],single=a['e2e_cycles'],dual=b['e2e_cycles'],speedup=a['e2e_cycles']/b['e2e_cycles'],
                                single_vmax=a['phases']['vertical_done']+a['phases']['horizontal_done'],dual_vmax=b['phases']['vertical_done']+b['phases']['horizontal_done'],
                                single_sau=a['phases']['transpose1_done']+a['phases']['complete'],dual_sau=b['phases']['transpose1_done']+b['phases']['complete'],
                                dual_overlap_cycles=b['overlap_cycles'],dual_parallel_bank_cycles=b['parallel_bank_cycles'],dual_denied_requests=b['denied_requests']))
    if comparisons:
        with (out/'comparisons.csv').open('w') as f:w=csv.DictWriter(f,fieldnames=list(comparisons[0]));w.writeheader();w.writerows(comparisons)
if __name__=='__main__':main()
