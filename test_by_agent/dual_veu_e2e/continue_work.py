"""Persistent build -> smoke -> complete E2E matrix -> report workflow."""
from pathlib import Path
import json
import subprocess
import traceback

HERE=Path(__file__).resolve().parent
ROOT=HERE.parents[1]
PYTHON='/home/ic/python38/bin/python3'
steps=[
    ('build',['bash',str(HERE/'build.sh')]),
    ('smoke',[PYTHON,str(HERE/'run.py'),'--smoke']),
    ('matrix',[PYTHON,str(HERE/'run.py')]),
    ('report',[PYTHON,str(HERE/'write_report.py')]),
]
completed=[]
def status(phase,state,**extra):
    payload=dict(phase=phase,state=state,completed=completed,**extra)
    temp=HERE/'workflow_status.tmp'
    temp.write_text(json.dumps(payload,indent=2)+'\n')
    temp.replace(HERE/'workflow_status.json')

for phase,cmd in steps:
    status(phase,'running')
    try:
        with (HERE/(phase+'_workflow.log')).open('w') as log:
            code=subprocess.call(cmd,cwd=ROOT,stdout=log,stderr=subprocess.STDOUT)
        if code:
            status(phase,'failed',returncode=code)
            raise SystemExit(code)
        completed.append(phase)
    except Exception:
        status(phase,'failed',detail=traceback.format_exc())
        raise
status('complete','passed')
