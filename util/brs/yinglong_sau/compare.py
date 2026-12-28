"""Compare bus handshakes at the rising edge before nonblocking assignments."""
import csv
import gzip
from collections import defaultdict
from itertools import chain, zip_longest

from cases import BASE, digest

ENTRY = 0x29110008
STATUS = 0x4001E004
PERIOD_PS = 1666
BOOT_GROUPS = {"fetch", "dbus", "instructions", "responses", "reads", "dma", "done", "entry"}
EVENT_GROUPS = ("fetch", "dbus", "csr", "start", "done", "busy",
                "a_valid", "b_valid", "result", "reads", "writes")

PINS = {
    "sau_crossbar_start": "start", "sau_crossbar_done": "done",
    "sau_sram_enable": "request", "sau_sram_addr": "addr",
    "sau_sram_wstrb": "strobe", "sau_sram_wdata": "wdata_hex",
    "sau_sram_rdata": "rdata_hex", "data_A_valid": "a_valid",
    "data_B_valid": "b_valid", "result_final_valid_o": "result",
    "ibus_out_req": "ibus_req", "ibus_out_addr": "ibus_addr",
    "dbus_out_req": "dbus_req", "dbus_out_addr": "dbus_addr",
    "dbus_out_wstrb": "dbus_wstrb", "dbus_out_wdata": "dbus_wdata",
    "ibus_in_rdata": "ibus_data_hex", "dma_wdata": "dma_data_hex",
    "dma_rdata": "dma_read_hex",
}


def check(ok, message):
    if not ok:
        raise ValueError(message)


def rtl_edges(path):
    # Signal changes at exactly t are the *post*-edge values. Apply each
    # change at the first rising edge strictly after it, even for delta cycles.
    changes = defaultdict(dict)
    first = last = None
    with gzip.open(path, "rt") as stream:
        next(stream)
        for line in stream:
            pin, time, bits = line.rstrip().split(",")
            pin = pin.rsplit(".", 1)[-1]
            time = int(time)
            if pin == "clk":
                if bits == "1":
                    if first is None:
                        first = time
                    else:
                        check(time - last == PERIOD_PS, "Unexpected RTL clock period")
                    last = time
                continue
            try:
                value = int(bits, 2)
            except ValueError:
                value = None
            changes[time][PINS.get(pin, pin)] = value
    check(first is not None, "Missing RTL clock")
    pending = iter(sorted(changes.items()))
    time, updates = next(pending)
    state = {}
    for edge, ps in enumerate(range(first, last + 1, PERIOD_PS)):
        while time < ps:
            state.update(updates)
            time, updates = next(pending, (last+1, {}))
        yield dict(state, edge=edge, ps=ps)


def gem5_edges(path):
    with path.open() as stream:
        for row in csv.DictReader(stream):
            yield {k: int(v, 16 if k.endswith("_hex") else 10) for k, v in row.items()}


def collect_boot(edges):
    """Read up to the first application fetch. Direct entry has no ROM events."""
    origin = None
    boot = dict(fetch=[], dbus=[], instructions=[], responses=[], reads=[], dma=[], done=[])
    for row in edges:
        if row["ibus_req"] and row["ibus_addr"] == ENTRY:
            if origin is None:
                return row, {}
            check(boot["fetch"][0] == [0, 0], "Missing ROM reset vector")
            boot["entry"] = row["edge"] - origin
            if "idma_stream_done_event" in row:
                check(boot["dma"] and len(boot["done"]) >= 2,
                      "Incomplete DMA boot")
                check([r[1] for r in boot["reads"]] == [w[2] for w in boot["dma"]],
                      "DMA flash and write data disagree")
            else:
                # Earlier FSDB exports contained the two CPU request ports only.
                for key in ("instructions", "responses", "reads", "dma", "done"):
                    del boot[key]
            return row, boot
        if origin is None:
            if not row["ibus_req"]:
                continue
            origin = row["edge"]
        i = row["edge"] - origin
        if row["ibus_req"]:
            boot["fetch"].append([i, row["ibus_addr"]])
        if row.get("ibus_in_resp"):
            check(row["ibus_data_hex"] is not None, f"Unknown ROM data at +{i}")
            boot["instructions"].append([i, f'{row["ibus_data_hex"]:032x}'])
        if row["dbus_req"]:
            mask = row["dbus_wstrb"]
            boot["dbus"].append([i, row["dbus_addr"], mask,
                                 row["dbus_wdata"] if mask else 0])
        if row.get("dbus_in_resp"):
            check(boot["dbus"], "Unexpected ROM DBus response")
            write = boot["dbus"][-1][2]
            boot["responses"].append([i, 0 if write else row["dbus_in_rdata"]])
        if row.get("dma_read") or (row.get("dma_rvalid") and row.get("dma_rready")):
            check(row["dma_read_hex"] is not None, f"Unknown DMA read at +{i}")
            boot["reads"].append([i, f'{row["dma_read_hex"]:032x}'])
        if row.get("dma_write") or (row.get("dma_wvalid") and row.get("dma_wready")):
            check(row["dma_data_hex"] is not None, f"Unknown DMA payload at +{i}")
            boot["dma"].append([i, row["dma_wlast"], f'{row["dma_data_hex"]:032x}'])
        if row.get("idma_stream_done_event"):
            boot["done"].append(i)
    raise ValueError("CPU did not reach the application entry")


def check_boot(ref, observed):
    check(ref["boot"] and observed["boot"], "Boot was skipped")
    for source, record in (("RTL", ref), ("gem5", observed)):
        check(record["boot"].keys() == BOOT_GROUPS, f"Incomplete {source} boot record")
    for key in ("boot_btb_index", "boot_mcycle"):
        check(ref[key] == observed[key],
              f'{key} RTL={ref[key]} gem5={observed[key]}')
    for key, expected in ref["boot"].items():
        actual = observed["boot"][key]
        if actual != expected:
            if isinstance(expected, list):
                expected, actual = next((a, b) for a, b in zip_longest(expected, actual)
                                        if a != b)
            raise ValueError(f"Boot {key} RTL={expected} gem5={actual}")


class DbusCheck:
    """Check CPU readback without adding derived data to the RTL event hashes.

    In these 64 KiB/bank tests the CPU reads the initial image, its own
    stores and SAU outputs. The mixed test's VEU output is consumed only by
    the SAU and is checked separately by mixed.py.
    """
    def __init__(self, image):
        self.memory = bytearray(3 * 65536)
        self.memory[:len(image)] = image
        self.pending = None

    def store(self, addr, mask, data, width):
        offset = addr - BASE
        check(0 <= offset <= len(self.memory)-width, f"Store outside SRAM at {addr:#x}")
        raw = data.to_bytes(width, "little")
        if mask == (1 << width) - 1:
            self.memory[offset:offset+width] = raw
        else:
            for lane, value in enumerate(raw):
                if mask & (1 << lane):
                    self.memory[offset+lane] = value

    def request(self, i, addr, mask, data):
        check(self.pending is None, f"Missing DBus response before +{i}")
        if addr == STATUS and mask == 15:
            return
        # DBus retains the byte address for subword accesses but returns
        # the entire aligned word. WSTRB selects the modified lanes.
        word = addr & ~3
        offset = word - BASE
        check(0 <= offset <= len(self.memory)-4, f"DBus outside SRAM at +{i}: {addr:#x}")
        if mask:
            self.store(word, mask, data, 4)
            expected = None
        else:
            expected = int.from_bytes(self.memory[offset:offset+4], "little")
        self.pending = (addr, expected)

    def response(self, i, value):
        check(self.pending is not None, f"Unexpected DBus response at +{i}")
        addr, expected = self.pending
        if expected is not None:
            check(value == expected, f"DBus read mismatch at +{i} address {addr:#x}: "
                  f"expected {expected:#x}, observed {value!r}")
        self.pending = None


def capture_events(folder, rtl=False, trace="m5out/bus.csv"):
    """Validate common bus timing before applying workload-specific checks."""
    events = {key: [] for key in EVENT_GROUPS}
    accepts, responses, ends = [], [], []
    pending = {}
    edges = rtl_edges(folder/"rtl_wave.csv.gz") if rtl else gem5_edges(folder/trace)
    entry, boot = collect_boot(edges)
    # Direct-entry cold runs omit response-only cycles in PipelineMiniCPU.
    # Both ROM-booted backends and the RTL must provide all responses.
    dbus = None
    if boot or rtl:
        check("dbus_in_resp" in entry and "dbus_in_rdata" in entry, "Missing DBus response signals")
        dbus = DbusCheck((folder/"dmem.bin").read_bytes())
    start = entry["edge"]
    times = dict(boot=boot, boot_btb_index=entry["r_write_pointer"],
                 boot_mcycle=entry["r_mcycle"])
    if rtl:
        times["entry_ps"] = entry["ps"]
        check(times["boot_btb_index"] in range(4), "Missing ROM BTB state")
    for row in chain([entry], edges):
        i = row["edge"] - start
        finished = False
        if row["ibus_req"]:
            events["fetch"].append([i, row["ibus_addr"]])
        if dbus and row["dbus_in_resp"]:
            dbus.response(i, row["dbus_in_rdata"])
        if row["dbus_req"]:
            mask = row["dbus_wstrb"]
            if dbus:
                dbus.request(i, row["dbus_addr"], mask, row["dbus_wdata"])
            events["dbus"].append([i, row["dbus_addr"], mask, row["dbus_wdata"] if mask else 0])
            finished = row["dbus_addr"] == STATUS and mask == 15
        if row["csr_ready"] and (row["csr_we"] or row["csr_re"]) and 0x200 <= row["csr_addr"] <= 0x20d:
            data = row["csr_wdata"] if row["csr_we"] else row["csr_rdata"]
            events["csr"].append([i, row["csr_addr"], row["csr_we"], data])
        for key in ("busy", "a_valid", "b_valid", "result", "start", "done"):
            if row[key]:
                events[key].append(i)
        if rtl:
            if row["flow_end"]:
                ends.append(i)
        else:
            if row["dropped"]:
                raise ValueError(f"SAU request dropped at +{i}")
            if row["accepted"]:
                accepts.append(i)
            if row["response"]:
                responses.append(i)
        if i in pending:
            beat = pending.pop(i)
            check(row["rdata_hex"] is not None, f"Unknown SRAM response at +{i}")
            beat.append(f'{row["rdata_hex"]:064x}')
        if row["request"]:
            addr, mask = row["addr"], row["strobe"]
            check(addr is not None and mask is not None, f"Unknown SRAM address or mask at +{i}")
            if mask:
                if dbus:
                    dbus.store(addr, mask, row["wdata_hex"], 32)
                events["writes"].append([i, addr, mask, f'{row["wdata_hex"]:064x}'])
            else:
                beat = [i, addr]
                events["reads"].append(beat)
                pending[i+3] = beat
        # STATUS ends the run *after* every handshake on that edge is checked.
        if finished:
            break
    else:
        raise ValueError("CPU did not report status")
    check(events["start"] and len(events["start"]) == len(events["done"]), "Unfinished SAU command")
    check(not pending and events["reads"] and events["csr"], "Incomplete memory or CSR trace")
    if rtl:
        check([t+1 for t in ends] == events["done"], "flow_end to done timing changed")
    else:
        requests = sorted(b[0] for b in events["reads"] + events["writes"])
        check(accepts == [i+1 for i in requests], "Incorrect SAU acceptance")
        check(responses == [i+3 for i in requests], "Incorrect SAU response timing")
    return events, times


def collect(folder, rtl=False, trace="m5out/bus.csv", diagnostic=False):
    raw = (folder/"dmem.bin").read_bytes()
    count = int((folder/"output_size").read_text())
    counter = BASE + len(raw)
    ref = raw[-2*count:-count]
    events, times = capture_events(folder, rtl, trace)
    writes = [d for d in events["dbus"] if d[1] in (counter, counter+4, STATUS) and d[2] == 15]
    loads = [d for d in events["dbus"] if not d[2] and BASE <= d[1] < counter]
    check(len(writes) == 3 and writes[0][1] == counter and writes[0][3] > 0 and
          writes[1][1] == counter+4 and writes[2][1] == STATUS,
          f"Missing CPU measurements {writes}")
    check(len(loads) == 2*count, f"CPU readback incomplete ({len(loads)} loads)")
    check(events["done"][-1] < writes[0][0] < loads[0][0] < loads[-1][0] < writes[1][0],
          "CPU measurement or verification occurred out of order")
    for offset in range(count):
        check(loads[2*offset][1] == counter-count+offset and
              loads[2*offset+1][1] == counter-2*count+offset,
              f"CPU did not read output and reference at byte {offset}")
    check(not any(mask and BASE <= addr < counter
                  for _, addr, mask, _ in events["dbus"]),
          "CPU overwrote an input, reference or output buffer")
    errors = 0
    written = set()
    for i, addr, mask, data in events["writes"]:
        offset = addr - (counter-count)
        check(mask == 0xffffffff and 0 <= offset <= count-32 and offset % 32 == 0,
              f"Invalid output address or mask at +{i}")
        actual = bytes.fromhex(data)[::-1]
        errors += sum(a != b for a, b in zip(actual, ref[offset:offset+32]))
        written.add(offset)
    check(len(written)*32 == count == len(events["writes"])*32, "Missing or duplicate output")
    check(writes[1][3] == errors and writes[2][3] == (4 if errors else 2),
          f"CPU/host verification disagree, host errors={errors}, DBus writes={writes}")
    check(diagnostic or errors == 0, f"Arithmetic mismatch in {errors}/{count} bytes")
    return dict(sha256=digest(folder), output_bytes=count, errors=errors, mcycle=writes[0][3],
                to_status=writes[2][0], events=events, **times)


def differences(expected, actual):
    for source, record in (("reference", expected), ("observed", actual)):
        check(record["events"].keys() == set(EVENT_GROUPS), f"Incomplete {source} event groups")
    for key in ("sha256", "output_bytes", "errors", "mcycle", "to_status"):
        if expected[key] != actual[key]:
            yield f'{key} RTL={expected[key]} gem5={actual[key]}'
    for key, reference in expected["events"].items():
        observed = actual["events"][key]
        if reference != observed:
            a, b = next((a, b) for a, b in zip_longest(reference, observed) if a != b)
            yield f"{key} RTL={a} gem5={b} (counts {len(reference)}/{len(observed)})"
