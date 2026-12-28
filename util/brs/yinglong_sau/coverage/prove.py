"""Inductive checks on the RTL scheduler and engine. Only the build copy gets observers."""
import argparse
from pathlib import Path
import subprocess


# Observe the actual next-state logic after sv2v conversion. The command width
# and the enum values follow SA_pkg.sv. No next-state logic is replaced.
MONITOR = """
  (* keep *) wire no_05 = !((cur_state == 0 || cur_state == 7) &&
                           cur_ins_state == 2) &&
                         !(cur_state == 0 && next_state == 5);
  (* keep *) wire no_15 = (cur_state != 1 || flow_times_cnt == flow_times) &&
                          !(cur_state == 1 && next_state == 5);
  reg [7:0] previous_cfg;
  reg check_cfg;
  always @(posedge clk) begin
    previous_cfg <= {reuse_mode_i, flow_times_i};
    check_cfg <= cur_state == 5 || cur_state == 1;
  end
  (* keep *) wire stable_cfg = !check_cfg ||
                  (previous_cfg == {reuse_mode_i, flow_times_i});
  (* keep *) wire counted = !(cur_state == 5 && data_last && last_ins_time);
  (* keep *) wire no_restart = !(ins_valid && (cur_state == 5 || cur_state == 1));
"""


ENGINE_MONITOR = """
  // A new grant needs a pending result. No latching over unread snapshots.
  (* keep *) wire safe_inputs =
      (!Flag_o || (storage_ready && !cal_finish_t)) &&
      !(storage_ready && macro_valid_out[0]) &&
      !(|(macro_valid_out & macro_stream_valid));
  (* keep *) wire token_ok = (&good_rows) &&
                             (!output_start_flag || storage_ready);
  (* keep *) wire no_02 = !(|coincidence);
"""


def once(text, needle, replacement):
    if text.count(needle) != 1:
        raise ValueError('Check the sv2v observer connection for ' + needle)
    return text.replace(needle, replacement)


def prove_rows(rtl, out):
    base = rtl/'hardware/src/sa_execute'
    files = ['SA_pkg.sv', 'DW02_mult_2_stage.v', 'SA_PE.sv', 'SA_PE_array.sv',
             'SA_ROW.sv', 'SA_ENGINE.sv']
    text = subprocess.check_output(
        ['sv2v', '-I', str(base)] + [str(base/name) for name in files],
        universal_newlines=True)
    # Connect two observations to each actual row, without changing any input.
    text = once(text, 'module SA_ROW (', 'module SA_ROW (audit_ok, audit_hit,')
    text = once(text, 'assign token_o =', """
      output wire audit_ok, audit_hit;
      assign audit_ok = state == 2'd2 || stream_cnt == 0;
      assign audit_hit = final_array_done && token_i;
      assign token_o =""")
    text = once(text, 'reg output_start_flag;', """
      wire [MACRO_ROW_NUM-1:0] good_rows, coincidence;
      reg output_start_flag;""")
    text = once(text, '.token_o(chain_token[gi])', """
        .audit_ok(good_rows[gi]), .audit_hit(coincidence[gi]),
        .token_o(chain_token[gi])""")
    before, engine = text.split('module SA_ENGINE (')
    engine = once(engine, 'endmodule', ENGINE_MONITOR + 'endmodule')
    (out/'engine.v').write_text(before + 'module SA_ENGINE (' + engine)

    # Only discard the numerical output. Delay chains, token and row logic
    # remain connected. Stop before SAT if data multipliers survive pruning.
    ops = ['read_verilog engine.v', 'chparam -set ROW_NUM 32 -set COL_NUM 32 SA_ENGINE',
           'hierarchy -top SA_ENGINE', 'delete -output */w:out_sum_final_q',
           'proc', 'opt', 'flatten', 'opt -full', 'opt_clean -purge', 'async2sync',
           'opt_clean', 'stat', 'select -assert-none t:$mul']
    # Establish token_ok from reset and preserve it in every arbitrary step.
    # Cover the initial 12 clocks, then prove the end of ANY 12-clock window
    # beginning in the invariant. Initial delay-chain contents are arbitrary
    # in this second check. Neither step assumes the target property no_02.
    common = ' -set rst_n 1 -set safe_inputs 1 -verify '
    short = 'sat -seq 2' + common + '-prove token_ok 1 -prove-skip 1 '
    window = 'sat -seq 12' + common + '-prove no_02 1 '
    ops.extend([short + '-set-at 1 rst_n 0', short + '-set-at 1 token_ok 1',
                window + '-set-at 1 rst_n 0',
                window + '-set-at 1 token_ok 1 -prove-skip 11'])
    run_proofs(out, 'engine', ops)
    print('RTL row0..7 02 excluded under grant and snapshot ownership conditions')


def run_proofs(out, name, ops):
    script = out/(name + '.ys')
    log = out/(name + '.log')
    script.write_text('\n'.join(ops) + '\n')
    with log.open('w') as f:
        subprocess.run(['yosys', '-s', script.name], cwd=out, stdout=f,
                       stderr=subprocess.STDOUT, check=True)
    if log.read_text().count('no model found: SUCCESS') != 4:
        raise RuntimeError('Check the four SAT proofs in ' + str(log))


def prove(rtl, out):
    out.mkdir(parents=True, exist_ok=True)
    src = rtl / 'hardware/src'
    with (out / 'scheduler.v').open('w') as f:
        result = subprocess.check_output([
            'sv2v', '-I', str(src / 'sa_element'), str(src / 'sa_execute/SA_pkg.sv'),
            str(src / 'sa_element/scheduler.sv')], universal_newlines=True)
        if result.count('endmodule') != 1:
            raise ValueError("Expected one scheduler")
        f.write(result.replace('endmodule', MONITOR + '\nendmodule'))
    # Prove reset -> invariant at the next edge, then an arbitrary one-step
    # induction from the invariant. All unmentioned inputs are symbolic.
    seq = 'sat -seq 2 -verify -prove-skip 1 '
    base = '-set-at 1 rst_n 0 -set-at 2 rst_n 1 '
    step = '-set rst_n 1 -set-at 1 '
    guards = '-set-at 1 counted 1 -set-at 1 no_restart 1 -set-at 2 stable_cfg 1 '
    ops = ['read_verilog scheduler.v', 'chparam -set SA_SIZE 32 scheduler',
           'prep -top scheduler', 'async2sync', 'opt_clean']
    for name, conditions in [('no_05', ''), ('no_15', guards)]:
        ops.append(seq + base + '-prove ' + name + ' 1')
        ops.append(seq + step + name + ' 1 ' + conditions + '-prove ' + name + ' 1')
    run_proofs(out, 'scheduler', ops)
    print('RTL scheduler 05 excluded after reset (base and step)')
    print('RTL scheduler 15 excluded with stable configuration, counted flows '
          'and no restart (base and step)')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('rtl', type=Path)
    p.add_argument('out', type=Path)
    args = p.parse_args()
    prove(args.rtl.resolve(), args.out.resolve())
    prove_rows(args.rtl.resolve(), args.out.resolve())
