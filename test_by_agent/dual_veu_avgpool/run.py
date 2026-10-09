#!/usr/bin/env python3
"""RV-driven AveragePooling_2x2: CPU gather, signed VREDSUM, CPU /4.
Reload consumed VLEN for every reduction. Input is NCHW, not prepacked windows.
"""
import argparse,csv,hashlib,importlib.util,json,re,subprocess,sys
from pathlib import Path
HERE=Path(__file__).resolve().parent;ROOT=HERE.parents[1];BASE=0x20010000
spec=importlib.util.spec_from_file_location('avg_enc',ROOT/'test_by_agent/rv_veu_e2e/gen_veu_e2e_hex.py')
enc=importlib.util.module_from_spec(spec);sys.modules[spec.name]=enc;spec.loader.exec_module(enc)

def load(rd,rs,offset,f3):return ((offset&4095)<<20)|(rs<<15)|(f3<<12)|(rd<<7)|3

def store(rs,base,offset,f3=0):return (((offset&4095)>>5)<<25)|(rs<<20)|(base<<15)|(f3<<12)|((offset&31)<<7)|0x23

def generate(case,C,H,W,cores,layout,pattern='mixed',reload=True,cached=False):
    assert cores in [1,2] and C*H*W<=8192
    if C%2==0:
        sc,sh,sw=C//2,H,W;split='channels'
        indices=[list(range(part*C*H*W//2,(part+1)*C*H*W//2)) for part in range(2)]
    else:
        assert H%4==0
        sc,sh,sw=C,H//2,W;split='height'
        indices=[[c*H*W+y*W+x for c in range(C) for y in range(part*H//2,(part+1)*H//2) for x in range(W)] for part in range(2)]
    data=bytearray((i*37+i//7*13)%256 for i in range(C*H*W))
    if pattern=='edges':
        windows=[[-128]*4,[127]*4,[-1,0,0,0],[-3,0,0,0],[-5,0,0,0],[1,0,0,0],[3,0,0,0],[5,0,0,0]]
        for c in range(C):
            for y in range(H//2):
                for x in range(W//2):
                    values=windows[(y*(W//2)+x)%len(windows)]
                    for (dy,dx),v in zip([(0,0),(0,1),(1,0),(1,1)],values):data[c*H*W+(2*y+dy)*W+2*x+dx]=v&255
    signed=lambda v:v if v<128 else v-256
    trunc=lambda n:(abs(n)//4)*(1 if n>=0 else -1)
    canonical_sums=[sum(signed(data[c*H*W+(2*y+dy)*W+2*x+dx]) for dy in range(2) for dx in range(2)) for c in range(C) for y in range(H//2) for x in range(W//2)]
    canonical=bytes(trunc(n)&255 for n in canonical_sums)
    memory=bytearray(0x18000);shards=[];refs=[];ref=BASE+0x10000
    for part in range(2):
        bank=BASE+(part*0x8000 if layout=='partition' else 0)
        offset=0 if layout=='partition' else part*0x1000
        src=bank+offset;win=bank+0x4000+part*0x20;sumaddr=bank+0x4100+part*0x20;out=bank+0x5000+part*0x1000
        local=bytes(data[i] for i in indices[part]);n=sc*(sh//2)*(sw//2)
        assert src+len(local)<=bank+0x4000 and out+n<=bank+0x8000
        memory[src-BASE:src-BASE+len(local)]=local;memory[win-BASE:win-BASE+16]=b'\xcc'*16
        memory[sumaddr-BASE:sumaddr-BASE+16]=b'\xa5'*16;memory[out-BASE:out-BASE+n]=b'\xa5'*n
        sums=[sum(signed(local[c*sh*sw+(2*y+dy)*sw+2*x+dx]) for dy in range(2) for dx in range(2)) for c in range(sc) for y in range(sh//2) for x in range(sw//2)]
        expected=bytes(trunc(v)&255 for v in sums)
        if split=='channels':assert expected==canonical[part*len(canonical)//2:(part+1)*len(canonical)//2]
        else:assert expected==bytes(canonical[c*H*W//4+y*(W//2)+x] for c in range(C) for y in range(part*H//4,(part+1)*H//4) for x in range(W//2))
        memory[ref-BASE:ref-BASE+n]=expected;refs.append([out,ref,n]);ref+=n
        shards.append(dict(src=src,window=win,sumaddr=sumaddr,out=out,shape=[sc,sh,sw],count=n,sums=sums))
    assert shards[0]['count']==shards[1]['count']
    code=[];markers={};sum_pcs=[];selected=0
    def emit(w):code.append(w)
    def imm(r,v):code.extend(enc.emit_load_imm(r,v))
    def marker(name,r):markers[name]=len(code)*4;emit(enc.encode_addi(r,0,1))
    def select(c):
        nonlocal selected
        # Executed inside a loop: always emit the selector for dual mode.
        if cores==2:imm(5,c);emit(enc.encode_vsetcsr(5,0x108))
        selected=c
    def wait(c):
        select(c);loop=len(code)*4;emit(enc.encode_vgetcsr(8,0x100));emit(enc.encode_andi(8,8,1));emit(enc.encode_bne(8,0,loop-len(code)*4))
    marker('begin',26)
    for part,s in enumerate(shards):
        imm(14+part,s['src']);imm(16+part,s['out']);imm(20+part,s['window']);imm(24+part,s['sumaddr'])
        for offset in range(4,16):emit(store(0,20+part,offset))
    imm(27,4)
    for c in range(cores):
        select(c)
        for csr,v in [(0x104,0x700),(0x106,0xffff),(0x105,128)]:imm(5,v);emit(enc.encode_vsetcsr(5,csr))
        if cached and cores==2:emit(enc.encode_vsetcsr(24+c,0x103))
    imm(13,sc);channel_loop=len(code)*4
    imm(12,sh//2);row_loop=len(code)*4
    imm(11,sw//2);col_loop=len(code)*4
    # Gather both windows before starting either VEU. CPU data access is
    # stalled while any VEU is active, so CPU gather cannot overlap compute.
    for part in range(2):
        for i,offset in enumerate([0,1,sw,sw+1]):emit(load(9,14+part,offset,4));emit(store(9,20+part,i))
    def prepare(part):
        select(part if cores==2 else 0)
        if reload:imm(5,128);emit(enc.encode_vsetcsr(5,0x105))
        if not (cached and cores==2):emit(enc.encode_vsetcsr(24+part,0x103))
    def start(part):
        select(part if cores==2 else 0);emit(enc.encode_vector(16,0,20+part,0))
    if cores==2 and cached:
        for part in range(2):
            prepare(part);emit(enc.encode_vector(16,0,20+part,0))
        for part in range(2):wait(part)
    elif cores==2:
        for part in range(2):prepare(part)
        for part in range(2):start(part)
        for part in range(2):wait(part)
    else:
        for part in range(2):prepare(part);start(part);wait(0)
    for part in range(2):
        sum_pcs.append(len(code)*4);emit(enc.encode_lw(9,24+part,0))
        emit((1<<25)|(27<<20)|(9<<15)|(4<<12)|(9<<7)|0x33) # DIV signed by 4, truncates toward zero
        emit(store(9,16+part,0));emit(enc.encode_addi(16+part,16+part,1));emit(enc.encode_addi(14+part,14+part,2))
    emit(enc.encode_addi(11,11,-1));emit(enc.encode_bne(11,0,col_loop-len(code)*4))
    gap=2*sw-2*(sw//2)
    for r in [14,15]:emit(enc.encode_addi(r,r,gap))
    emit(enc.encode_addi(12,12,-1));emit(enc.encode_bne(12,0,row_loop-len(code)*4))
    for r in [14,15]:emit(enc.encode_addi(r,r,(sh%2)*sw))
    emit(enc.encode_addi(13,13,-1));emit(enc.encode_bne(13,0,channel_loop-len(code)*4))
    marker('complete',28);imm(10,0)
    for actual,reference,n in refs:
        imm(18,actual);imm(19,reference);imm(11,n);loop=len(code)*4
        emit(load(8,18,0,4));emit(load(9,19,0,4));emit(enc.encode_xor(8,8,9));emit(enc.encode_or(10,10,8))
        emit(enc.encode_addi(18,18,1));emit(enc.encode_addi(19,19,1));emit(enc.encode_addi(11,11,-1));emit(enc.encode_bne(11,0,loop-len(code)*4))
    markers['check']=len(code)*4;emit(enc.encode_addi(10,10,0));emit(0x00100073)
    assert len(code)*4<=0x4000
    meta=dict(C=C,H=H,W=W,cores=cores,layout=layout,pattern=pattern,reload_vlen=reload,cached_dual_config=cached and cores==2,split=split,shards=shards,refs=refs,markers=markers,sum_pcs=sum_pcs,
              input_sha256=hashlib.sha256(data).hexdigest(),output_sha256=hashlib.sha256(canonical).hexdigest(),outputs=len(canonical),code_bytes=len(code)*4)
    (case/'instr.hex').write_text('\n'.join(f'{w:08x}' for w in code)+'\n');(case/'data.bin').write_bytes(memory)
    (case/'metadata.json').write_text(json.dumps(meta,indent=2)+'\n');return meta

def verify(case,meta):
    log=(case/'run.log').read_text();assert 'PipelineMiniCPU completed test' in log and 'fatal:' not in log and 'panic:' not in log,log[-2500:]
    marks={};sums=[[],[]]
    with (case/'cpu.trace').open() as f:
        for line in f:
            if 'retire=1' not in line:continue
            fields=dict(re.findall(r'(\w+)=([^\s]+)',line));pc=int(fields['retire_pc'],0)
            if pc in meta['markers'].values():marks[pc]=fields
            if pc in meta['sum_pcs']:
                v=int(fields['wb_data'],0);sums[meta['sum_pcs'].index(pc)].append(v if v<0x80000000 else v-0x100000000)
    assert all(pc in marks for pc in meta['markers'].values()),marks
    assert int(marks[meta['markers']['check']]['wb_data'],0)==0,'Final output mismatch'
    for part in range(2):assert sums[part]==meta['shards'][part]['sums'],('32-bit sum mismatch',part,sums[part][:10])
    stats={}
    for line in (case/'stats.txt').read_text().splitlines():
        fields=line.split()
        if len(fields)>=2:
            try:stats[fields[0]]=int(float(fields[1]))
            except ValueError:pass
    n=meta['outputs']
    for name in ['veu_operation_start_count','veu_operation_complete_count','veu_memory_reads','veu_memory_writes']:
        assert stats['system.pipeline.'+name]==n,(name,stats.get('system.pipeline.'+name))
    assert stats['system.mikui_sau.mikuiSau.acceptedCommands']==0
    active={};last_cycle=0;overlap=0;durations=[];bank_seen=set();served={};denied=0;commits=0
    with (case/'veu.fabric.csv').open() as f:
        for e in csv.DictReader(f):
            cycle=int(e['cycle'])
            if len(active)==2:overlap+=cycle-last_cycle
            last_cycle=cycle
            if e['event']=='start':assert e['core'] not in active;active[e['core']]=cycle
            elif e['event']=='done':durations.append(cycle-active.pop(e['core']))
            elif e['event'] in ['request','commit']:
                bank=int(e['bank']);core=int(e['core']);address=int(e['address'])
                candidates=[s for part,s in enumerate(meta['shards']) if (part==core or meta['cores']==1)]
                expected=[s['sumaddr'] if e['write']=='1' else s['window'] for s in candidates]
                assert address in expected,(e,expected)
                if meta['layout']=='partition' and meta['cores']==2:assert bank==core
                if e['event']=='commit':commits+=1
                elif e['grant']=='1':
                    key=(cycle,bank);assert key not in bank_seen;bank_seen.add(key);served[cycle]=served.get(cycle,0)+1
                else:denied+=1
    assert not active and commits==2*n and len(durations)==n
    if meta['layout']=='partition':assert denied==0
    cycles={name:int(marks[pc]['cpu_cycle']) for name,pc in meta['markers'].items()}
    return dict(**meta,status='PASS',e2e_cycles=cycles['complete']-cycles['begin'],overlap_cycles=overlap,parallel_bank_cycles=sum(v==2 for v in served.values()),denied_requests=denied,
                veu_operation_cycle_sum=sum(durations),veu_operation_durations=sorted(set(durations)),program_cycles=stats['system.pipeline.cycle_count'])

def main():
    p=argparse.ArgumentParser();p.add_argument('--smoke',action='store_true');p.add_argument('--cached',action='store_true');args=p.parse_args()
    out=HERE/('cached_smoke' if args.smoke and args.cached else 'cached_runs' if args.cached else 'smoke' if args.smoke else 'runs');out.mkdir(exist_ok=True);rows=[]
    shapes=[(2,4,8,'edges')] if args.smoke else [(1,32,32,'mixed'),(2,32,32,'mixed'),(1,64,64,'mixed'),(2,64,64,'mixed'),(1,32,256,'mixed'),(1,256,32,'mixed'),(2,4,8,'edges'),(2,3,5,'mixed'),(2,7,9,'mixed')]
    for C,H,W,pattern in shapes:
      for layout in ['same','partition']:
       for cores in [1,2]:
        name=f'c{C}_h{H}_w{W}_{pattern}_{layout}_n{cores}';case=out/name;case.mkdir(exist_ok=True);meta=generate(case,C,H,W,cores,layout,pattern,cached=args.cached)
        cmd=[str(ROOT/'build/RISCV/gem5.opt'),'-d',str(case),str(ROOT/'configs/brs/run_pipeline_mini.py'),
             '--mem-system','rtl-npu-lpnpu-mikui-decompress-dma','--veu-model','timing','--veu-bank-fabric','--veu-count',str(cores),
             '--veu-execute-latency','1','--veu-execute-ii','2','--veu-finish-cycles','3','--veu-cycle-trace',str(case/'veu'),
             '--program-file',str(case/'instr.hex'),'--dmem-image',str(case/'data.bin'),'--cycle-trace',str(case/'cpu.trace'),
             '--cycle-trace-compact','--quiet-cycle-console','--no-icache','--terminate-on-ebreak','--max-cycles','2000000']
        (case/'command.json').write_text(json.dumps(cmd,indent=2)+'\n')
        with (case/'run.log').open('w') as log:r=subprocess.run(cmd,cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,timeout=120)
        assert r.returncode==0,(name,(case/'run.log').read_text()[-2000:])
        row=verify(case,meta);rows.append(row);(out/'raw.json').write_text(json.dumps(rows,indent=2)+'\n')
        print(name,'PASS',row['e2e_cycles'],'overlap',row['overlap_cycles'],flush=True)
    comparisons=[]
    for a in rows:
        if a['cores']!=1:continue
        b=next(b for b in rows if b['cores']==2 and all(b[k]==a[k] for k in ['C','H','W','pattern','layout']))
        assert a['input_sha256']==b['input_sha256'] and a['output_sha256']==b['output_sha256'] and a['shards']==b['shards']
        comparisons.append(dict(C=a['C'],H=a['H'],W=a['W'],pattern=a['pattern'],layout=a['layout'],outputs=a['outputs'],single=a['e2e_cycles'],dual=b['e2e_cycles'],speedup=a['e2e_cycles']/b['e2e_cycles'],
                                single_veu_cycle_sum=a['veu_operation_cycle_sum'],dual_veu_cycle_sum=b['veu_operation_cycle_sum'],dual_overlap_cycles=b['overlap_cycles'],dual_parallel_bank_cycles=b['parallel_bank_cycles'],dual_denied=b['denied_requests']))
    with (out/'comparisons.csv').open('w') as f:w=csv.DictWriter(f,fieldnames=list(comparisons[0]));w.writeheader();w.writerows(comparisons)
    manifest={'files':{},'firmware':'RV machine code following AveragePooling_2x2 algorithm, with per-operation VLEN reload',
              'included':['CPU gather of four NCHW pixels','scratch initialization','VEU configuration and polling','signed 32-bit reduction','CPU signed division by four','CPU final output writes'],
              'excluded':['malloc/free','input/reference preload','initial sharding and final assembly','output validation'], 'ticks_per_cycle':10000}
    for p in [ROOT/'build/RISCV/gem5.opt',Path(__file__),Path('/home/zly/work/kuiloong-toolchain-retry/kuiloong-NN/acenn/matrix/avgpool.hpp')]:
        h=hashlib.sha256()
        with p.open('rb') as f:
            for block in iter(lambda:f.read(1024*1024),b''):h.update(block)
        manifest['files'][str(p)]=h.hexdigest()
    (out/'provenance.json').write_text(json.dumps(manifest,indent=2)+'\n')
if __name__=='__main__':main()
