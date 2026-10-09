"""Run the original single-VEU RV tests with study fabric disabled."""
from pathlib import Path
import json
import os
import importlib.util
import subprocess

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[1]
PYTHON='/home/ic/python38/bin/python3'
OUT=HERE/'legacy_regression'
OUT.mkdir(exist_ok=True)
spec=importlib.util.spec_from_file_location('original_verifier',ROOT/'test_by_agent/rv_veu_e2e/verify_veu_e2e.py')
verifier=importlib.util.module_from_spec(spec);spec.loader.exec_module(verifier)
rows=[]
for op in ['vadd_vector','vmul']:
    for vlen in [128,1024]:
        case=OUT/('{}_{:04d}'.format(op,vlen))
        case.mkdir(exist_ok=True)
        subprocess.run([PYTHON,str(ROOT/'test_by_agent/rv_veu_e2e/gen_veu_e2e_hex.py'),
            '--case',op,'--vlen',str(vlen),'--outdir',str(case)],check=True,cwd=ROOT)
        env=dict(os.environ,BRS_RETIRE_TRACE='1')
        with (case/'run.log').open('w') as log:
            subprocess.run([str(ROOT/'build/RISCV/gem5.opt'),'-d',str(case),
                str(ROOT/'configs/brs/run_pipeline_mini.py'),
                '--mem-system','spirit-like','--veu-model','timing',
                '--veu-timing-profile',str(ROOT/'configs/brs/veu_timing_profile.csv'),
                '--veu-terminal-behavior',str(ROOT/'configs/brs/veu_terminal_behavior.csv'),
                '--veu-cycle-trace',str(case/'veu_cycle_trace.csv'),
                '--program-file',str(case/'instr_mem.hex'),'--dmem-hex',str(case/'data_mem.hex'),
                '--imem-base','0x0','--dmem-base','0x0','--no-icache',
                '--quiet-cycle-console','--max-cycles','10000'],cwd=ROOT,
                env=env,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=90)
        with (case/'verify.log').open('w') as log:
            result=subprocess.run([PYTHON,str(ROOT/'test_by_agent/rv_veu_e2e/verify_veu_e2e.py'),
                '--metadata',str(case/'metadata.json'),'--stats',str(case/'stats.txt'),
                '--trace',str(case/'veu_cycle_trace.csv'),'--run-log',str(case/'run.log')],
                cwd=ROOT,stdout=log,stderr=subprocess.STDOUT,timeout=90)
        # The stock verifier assumes legacy timing-source counters; the checked-in
        # profile is now rtl_sim. Preserve its output and compare against the
        # original binary instead of changing that verifier or hiding the mismatch.
        metadata=json.loads((case/'metadata.json').read_text())
        stats=verifier.read_stats(case/'stats.txt')
        assert verifier.last_retired_value(case/'run.log','x10')==0
        verifier.validate_trace(verifier.trace_events(case/'veu_cycle_trace.csv'),metadata)
        # Expected source counters come from the configured profile, rather
        # than the old verifier's fixed legacy-source assumption.
        import csv
        profile=list(csv.DictReader((ROOT/'configs/brs/veu_timing_profile.csv').open()))
        matches=[r for r in profile if r['op']==metadata['op'] and
            r['scalar_en']==str(metadata['scalar_en']) and r['mask_class']==metadata['mask_class'] and
            r['source_set']==metadata['source_set'] and r['chunk_class']==str(metadata['chunks']) and
            r['mode'] in ['*',str((metadata['config']>>7)&3)]]
        assert len(matches)==1,matches
        source=matches[0]['timing_source']
        expected_stats={'veu_operation_start_count':1,'veu_operation_complete_count':1,
            'veu_memory_reads':metadata['expected_reads'],'veu_memory_writes':metadata['expected_writes'],
            'veu_unexpected_responses':0,'veu_current_outstanding_reads':0,'veu_illegal_operations':0,
            'veu_profile_hits':1,'veu_profile_misses':0,'veu_profile_fallbacks':0,
            'veu_timing_rtl_sim_uses':int(source=='rtl_sim'),
            'veu_timing_legacy_uses':int(source=='legacy'),
            'veu_control_timing_rtl_sim_uses':int(source=='rtl_sim'),
            'veu_control_timing_default_uses':int(source!='rtl_sim')}
        for key,value in expected_stats.items():
            assert verifier.stat(stats,key)==value,(case,key,verifier.stat(stats,key),value)
        assert verifier.stat(stats,'cycle_count')<10000
        rows.append(dict(op=op,vlen_bits=vlen,status='PASS',
            checks='RV output, all trace addresses/response IDs, counters matching configured RTL profile',
            stats={k:verifier.stat(stats,k) for k in expected_stats},
            stock_verifier_returncode=result.returncode,
            stock_verifier_detail=(case/'verify.log').read_text().strip()))
        print(op,vlen,'legacy default PASS',flush=True)
(OUT/'summary.json').write_text(json.dumps(rows,indent=2)+'\n')
