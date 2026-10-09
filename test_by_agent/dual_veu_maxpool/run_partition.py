#!/usr/bin/env python3
"""Complete pool with two preplaced shards, each wholly inside its own bank.
One-core baseline processes the identical shards serially, with identical SAU.
"""
import csv, hashlib, json, subprocess
from pathlib import Path
from run import HERE, ROOT, BASE, enc, verify

def generate(case,C,M,K,cores):
    assert C*M*K<=8192 and cores in [1,2]
    data=bytes((i*37+i//7*13)%256 for i in range(C*M*K))
    if C%2==0:
        shape=(C//2,M,K)
        indices=[list(range(c*C*M*K//2,(c+1)*C*M*K//2)) for c in range(2)]
        split='channels'
    elif M%64==0:
        shape=(C,M//2,K)
        indices=[[c*M*K+y*K+x for c in range(C) for y in range(part*M//2,(part+1)*M//2) for x in range(K)] for part in range(2)]
        split='height'
    elif K%64==0:
        shape=(C,M,K//2)
        indices=[[c*M*K+y*K+x for c in range(C) for y in range(M) for x in range(part*K//2,(part+1)*K//2)] for part in range(2)]
        split='width'
    else:raise ValueError('Each shard needs H/W divisible by 32 for the current SAU tile')
    sc,sm,sk=shape;assert sm%32==sk%32==0
    memory=bytearray(0x18000);identity=BASE+0x17000;refcursor=BASE+0x14000
    memory[identity-BASE:identity-BASE+256]=bytes(int(i//16==i%16) for i in range(256))
    shards=[];refs=[];signed=lambda v:v if v<128 else v-256
    canonical=bytes(max(signed(data[c*M*K+(2*y+dy)*K+2*x+dx]) for dy in range(2) for dx in range(2))&255 for c in range(C) for y in range(M//2) for x in range(K//2))
    for part in range(2):
        local=bytes(data[i] for i in indices[part]);bank=BASE+part*0x8000
        bases=[bank+off for off in [0,0x2000,0x4000,0x5000,0x6000]]
        sizes=[len(local),len(local)//2,len(local)//2,len(local)//4,len(local)//4]
        assert all(bank<=a and a+n<=bank+0x8000 for a,n in zip(bases,sizes))
        assert all(a+n<=b for a,n,b in zip(bases,sizes,bases[1:]))
        memory[bank-BASE:bank-BASE+len(local)]=local
        expected=bytes(max(signed(local[c*sm*sk+(2*y+dy)*sk+2*x+dx]) for dy in range(2) for dx in range(2))&255 for c in range(sc) for y in range(sm//2) for x in range(sk//2))
        # Check the sharded final reference against the original tensor's pool.
        if split=='channels':
            expected_canonical=canonical[part*len(canonical)//2:(part+1)*len(canonical)//2]
        elif split=='height':
            expected_canonical=bytes(canonical[c*M*K//4+y*(K//2)+x] for c in range(C) for y in range(part*M//4,(part+1)*M//4) for x in range(K//2))
        else:
            expected_canonical=bytes(canonical[c*M*K//4+y*(K//2)+x] for c in range(C) for y in range(M//2) for x in range(part*K//4,(part+1)*K//4))
        assert expected==expected_canonical
        vertical=bytes(max(signed(local[c*sm*sk+(2*y+dy)*sk+x]) for dy in range(2))&255 for c in range(sc) for y in range(sm//2) for x in range(sk))
        transposed=bytes(vertical[c*sm*sk//2+y*sk+x] for c in range(sc) for x in range(sk) for y in range(sm//2))
        horizontal=bytes(expected[c*sm*sk//4+y*(sk//2)+x] for c in range(sc) for x in range(sk//2) for y in range(sm//2))
        for address,n,reference in zip(bases[1:],sizes[1:],[vertical,transposed,horizontal,expected]):
            memory[address-BASE:address-BASE+n]=b'\xa5'*n
            memory[refcursor-BASE:refcursor-BASE+n]=reference
            refs.append([address,refcursor,n]);refcursor+=n
        shards.append(dict(owner=part,bases=bases,sizes=sizes,shape=shape,canonical_input_indices=indices[part]))
    assert refcursor<=identity
    code=[];jobs=[];tiles=[];markers={};selected=0
    def emit(w):code.append(w)
    def imm(r,v):code.extend(enc.emit_load_imm(r,v))
    def marker(name,r):markers[name]=len(code)*4;emit(enc.encode_addi(r,0,1))
    def select(core):
        nonlocal selected
        if core!=selected:imm(5,core);emit(enc.encode_vsetcsr(5,0x108));selected=core
    def wait(core):
        select(core);loop=len(code)*4
        emit(enc.encode_vgetcsr(8,0x100));emit(enc.encode_andi(8,8,1));emit(enc.encode_bne(8,0,loop-len(code)*4))
    def phase(source_slot,target_slot,rows,cols):
        tasks=[]
        for shard in shards:
            src=shard['bases'][source_slot];out=shard['bases'][target_slot]
            tasks.append([(src+c*rows*cols+y*cols,src+c*rows*cols+(y+1)*cols,out+c*rows*cols//2+y//2*cols,cols) for c in range(sc) for y in range(0,rows,2)])
        assert len(tasks[0])==len(tasks[1])
        for core in range(cores):
            select(core)
            for csr,value in [(0x104,0x700),(0x106,0xffff)]:imm(5,value);emit(enc.encode_vsetcsr(5,csr))
        for pair in zip(*tasks):
            groups=[list(enumerate(pair))] if cores==2 else [[(0,pair[0])],[(0,pair[1])]]
            for group in groups:
                for core,j in group:
                    select(core);imm(5,cols*8);emit(enc.encode_vsetcsr(5,0x105));imm(5,j[2]);emit(enc.encode_vsetcsr(5,0x103))
                for core,j in group:
                    select(core);imm(6,j[0]);imm(7,j[1]);emit(enc.encode_vector(3,0,6,7));jobs.append([core,*j])
                for core,j in group:wait(core)
    def sau(index,lo,hi):
        imm(6,lo);imm(7,hi);emit((index<<25)|(7<<20)|(6<<15)|(1<<12)|0x6b)
    def transpose(source_slot,target_slot,rows,cols):
        for shard in shards:
            src=shard['bases'][source_slot];out=shard['bases'][target_slot]
            for c in range(sc):
                for y in range(0,rows,16):
                    for x in range(0,cols,16):
                        ra=src+c*rows*cols+y*cols+x;wa=out+c*rows*cols+x*rows+y
                        sau(0,0,0x81);sau(3,1|((cols//16)<<8)|((rows//16)<<16),1|(1<<16))
                        sau(6,identity&0xfffff,ra&0xfffff);sau(9,1|((wa&0xfffff)<<9),(1<<22)|(1<<24))
                        loop=len(code)*4;emit((10<<25)|(1<<12)|(8<<7)|0x6b);imm(9,0x80000000)
                        emit((9<<20)|(8<<15)|(7<<12)|(8<<7)|0x33);emit(enc.encode_bne(8,0,loop-len(code)*4));tiles.append([ra,wa,rows,cols])
    marker('begin',25);phase(0,1,sm,sk);marker('vertical_done',24)
    transpose(1,2,sm//2,sk);marker('transpose1_done',23)
    phase(2,3,sk,sm//2);marker('horizontal_done',22)
    transpose(3,4,sk//2,sm//2);marker('complete',26)
    imm(10,0)
    for actual,reference,n in refs:
        imm(11,actual);imm(12,reference);imm(13,n//4);loop=len(code)*4
        emit(enc.encode_lw(14,11,0));emit(enc.encode_lw(15,12,0));emit(enc.encode_xor(16,14,15));emit(enc.encode_or(10,10,16))
        emit(enc.encode_addi(11,11,4));emit(enc.encode_addi(12,12,4));emit(enc.encode_addi(13,13,-1));emit(enc.encode_bne(13,0,loop-len(code)*4))
    markers['check']=len(code)*4;emit(enc.encode_addi(10,10,0));emit(0x00100073)
    assert len(code)*4<=0x4000,(C,M,K,len(code)*4)
    meta=dict(C=C,M=M,K=K,cores=cores,layout='partition',split=split,shards=shards,bases=[s['bases'] for s in shards],markers=markers,jobs=jobs,tiles=tiles,refs=refs,
              input_sha256=hashlib.sha256(data).hexdigest(),output_sha256=hashlib.sha256(canonical).hexdigest(),code_bytes=len(code)*4,
              baseline='same_two_preplaced_shards_serial' if cores==1 else 'same_two_preplaced_shards_parallel')
    (case/'instr.hex').write_text('\n'.join(f'{w:08x}' for w in code)+'\n');(case/'data.bin').write_bytes(memory)
    (case/'metadata.json').write_text(json.dumps(meta,indent=2)+'\n');return meta

def main():
    out=HERE/'partition_runs';out.mkdir(exist_ok=True);results=[]
    shapes=[(1,32,64),(1,64,32),(1,64,64),(2,32,32),(1,32,256),(1,256,32),(1,64,128),(2,64,64)]
    for C,M,K in shapes:
      for cores in [1,2]:
        name=f'c{C}_h{M}_w{K}_partition_n{cores}';case=out/name;case.mkdir(exist_ok=True);meta=generate(case,C,M,K,cores)
        cmd=[str(ROOT/'build/RISCV/gem5.opt'),'-d',str(case),str(ROOT/'configs/brs/run_pipeline_mini.py'),
             '--mem-system','rtl-npu-lpnpu-mikui-decompress-dma','--veu-model','timing','--veu-bank-fabric','--veu-count',str(cores),
             '--veu-execute-latency','1','--veu-execute-ii','2','--veu-finish-cycles','3','--veu-cycle-trace',str(case/'veu'),
             '--program-file',str(case/'instr.hex'),'--dmem-image',str(case/'data.bin'),'--cycle-trace',str(case/'cpu.trace'),
             '--cycle-trace-compact','--quiet-cycle-console','--sau-cycle-trace',str(case/'sau.csv'),
             '--sau-output-trace',str(case/'sau_output.csv'),'--no-icache','--terminate-on-ebreak','--max-cycles','1000000']
        (case/'command.json').write_text(json.dumps(cmd,indent=2)+'\n')
        with (case/'run.log').open('w') as log:r=subprocess.run(cmd,cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,timeout=120)
        assert r.returncode==0,(name,(case/'run.log').read_text()[-2500:])
        row=verify(case,meta)
        assert row['denied_requests']==0
        for event in csv.DictReader((case/'veu.fabric.csv').open()):
            if event['event'] in ['request','commit']:
                address=int(event['address']);bank=(address-BASE)//0x8000
                assert bank in [0,1]
                if cores==2:assert bank==int(event['core']),(name,event)
        results.append(row);(out/'raw.json').write_text(json.dumps(results,indent=2)+'\n')
        print(name,'PASS',row['e2e_cycles'],row['phases'],row['parallel_bank_cycles'],flush=True)
    comparisons=[]
    previous=json.loads((HERE/'runs/raw.json').read_text())
    for a in results:
        if a['cores']!=1:continue
        b=next(b for b in results if b['cores']==2 and all(b[k]==a[k] for k in ['C','M','K']))
        assert a['bases']==b['bases'] and a['input_sha256']==b['input_sha256'] and a['output_sha256']==b['output_sha256']
        old=next(r for r in previous if all(r[k]==a[k] for k in ['C','M','K']))
        assert old['input_sha256']==a['input_sha256'] and old['output_sha256']==a['output_sha256']
        comparisons.append(dict(C=a['C'],M=a['M'],K=a['K'],layout='partition',split=a['split'],single=a['e2e_cycles'],dual=b['e2e_cycles'],speedup=a['e2e_cycles']/b['e2e_cycles'],
             single_vmax=a['phases']['vertical_done']+a['phases']['horizontal_done'],dual_vmax=b['phases']['vertical_done']+b['phases']['horizontal_done'],
             single_sau=a['phases']['transpose1_done']+a['phases']['complete'],dual_sau=b['phases']['transpose1_done']+b['phases']['complete'],
             dual_overlap_cycles=b['overlap_cycles'],dual_parallel_bank_cycles=b['parallel_bank_cycles'],dual_denied_requests=b['denied_requests']))
    with (out/'comparisons.csv').open('w') as f:w=csv.DictWriter(f,fieldnames=list(comparisons[0]));w.writeheader();w.writerows(comparisons)
    paths=[ROOT/'build/RISCV/gem5.opt',Path(__file__),HERE/'run.py']
    manifest={'files':{},'preload_excluded':'Input sharding/placement, identity and reference preloaded; no timed input packing or final shard assembly',
              'baseline':'Same physical shards, same SAU operations, one VEU serial versus two VEUs in distinct banks',
              'unsupported_original_shape':'1x32x32 cannot split into two shards with H/W each divisible by 32'}
    for p in paths:
        h=hashlib.sha256()
        with p.open('rb') as f:
            for block in iter(lambda:f.read(1024*1024),b''):h.update(block)
        manifest['files'][str(p.relative_to(ROOT))]=h.hexdigest()
    (out/'provenance.json').write_text(json.dumps(manifest,indent=2)+'\n')
if __name__=='__main__':main()
