"""Profile qemu-arm on the ARMv7 suite: CPU time per test, and perf samples by guest function and QEMU symbol."""
import bisect, collections, concurrent.futures as cf, glob, os, re, resource, subprocess, sys
part = re.search(r"CPU part\s*: (\S+)", open("/proc/cpuinfo").read())[1]
ncpu = os.cpu_count()
print("CPU part", part, "cores", ncpu, flush=True)
Q = ["qemu/qemu-arm", "-L", "/usr/arm-linux-gnueabihf"]
perf = (glob.glob("/usr/lib/linux-tools/*/perf") or ["perf"])[0]

def cpu(args):
    p = subprocess.Popen(Q + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    out = p.stdout.read()
    _, st, ru = os.wait4(p.pid, 0)
    if st or "test result: ok" not in out:
        print("FAIL", args, out[-800:], flush=True)
    return ru.ru_utime + ru.ru_stime

# 1. CPU time of each test alone, ncpu at a time.
tests = []
for b in () if os.environ.get("NOTEST") else ("tests", "verified_garbage"):
    pass
for b in ("tests", "verified_garbage"):
    out = subprocess.run(Q + [f"guest/{b}", "--list", "--format", "terse"], capture_output=True, text=True).stdout
    tests += [(b, l[:-6]) for l in out.splitlines() if l.endswith(": test")]
if os.environ.get("NOTEST"):
    tests = tests[:ncpu]
with cf.ThreadPoolExecutor(ncpu) as ex:
    t = dict(zip(tests, ex.map(lambda bt: cpu([f"guest/{bt[0]}", "--exact", bt[1], "--test-threads", "1"]), tests)))
tot = sum(t.values())
print(f"PERTEST {part} total {tot:.1f} s, {len(t)} tests", flush=True)
for (b, n), s in sorted(t.items(), key=lambda x: -x[1])[:60]:
    print(f"TEST {part} {s:7.2f} {100 * s / tot:5.1f}% {b} {n}")

# 2. perf over the whole suite as CI runs it.
syms = {}
LDB = {}
HOT = collections.Counter()
for b in ("tests", "verified_garbage"):
    pg = subprocess.run(Q + ["-d", "page", "-D", f"/tmp/pg-{b}", f"guest/{b}", "--list"], capture_output=True)
    sc = int(re.search(r"start_code\s+0x([0-9a-f]+)", open(f"/tmp/pg-{b}").read())[1], 16)
    hdr = subprocess.run(["arm-linux-gnueabihf-readelf", "-lW", f"guest/{b}"], capture_output=True, text=True).stdout
    v0 = min(int(m[1], 16) for m in re.finditer(r"LOAD\s+0x[0-9a-f]+ (0x[0-9a-f]+)", hdr))
    bias = sc - (v0 & ~0xfff)
    print("BIAS", b, hex(sc), hex(v0), hex(bias), flush=True)
    nm = subprocess.run(["arm-linux-gnueabihf-nm", "-n", "-C", "--defined-only", f"guest/{b}"], capture_output=True, text=True).stdout
    s = [(int(l[:8], 16) + bias, l[11:]) for l in nm.splitlines() if l[9] in "tTwW"]
    st = subprocess.run(Q[:1] + ["-strace"] + Q[1:] + [f"guest/{b}", "--list"], capture_output=True, text=True).stderr
    fds, seen = {}, set()
    for l in st.splitlines():
        m = re.search(r'openat\(.*?"([^"]+\.so[^"]*)".*= (\d+)$', l)
        if m:
            fds[m[2]] = m[1]
        m = re.search(r"mmap2\([^,]+,\d+,[^,]*PROT_EXEC[^,]*,[^,]*,(\d+),0\) = (0x[0-9a-f]+)", l)
        if m and m[1] in fds and fds[m[1]] not in seen:
            seen.add(fds[m[1]])
            lib = "/usr/arm-linux-gnueabihf" + fds[m[1]]
            base = int(m[2], 16)
            print("LIB", b, hex(base), lib, flush=True)
            out = subprocess.run(["arm-linux-gnueabihf-nm", "-n", "-D", "--defined-only", lib], capture_output=True, text=True).stdout
            out += subprocess.run(["arm-linux-gnueabihf-nm", "-n", "--defined-only", lib], capture_output=True, text=True).stdout
            s += [(int(x[:8], 16) + base, x[11:] + " @" + os.path.basename(lib)) for x in out.splitlines() if len(x) > 11 and x[9] in "tTwWi"]
    rx = [int(m[1], 16) for m in re.finditer(r"^([0-9a-f]+)-[0-9a-f]+ [0-9a-f]+ r-x", open(f"/tmp/pg-{b}").read(), re.M)]
    ldb = min(a for a in rx if a >= 0x40000000)
    print("LIB", b, hex(ldb), "ld.so", flush=True)
    out = subprocess.run(["arm-linux-gnueabihf-nm", "-n", "--defined-only", "/usr/arm-linux-gnueabihf/lib/ld-linux-armhf.so.3"], capture_output=True, text=True).stdout
    out += subprocess.run(["arm-linux-gnueabihf-nm", "-n", "-D", "--defined-only", "/usr/arm-linux-gnueabihf/lib/ld-linux-armhf.so.3"], capture_output=True, text=True).stdout
    LDB[b] = ldb
    s += [(int(x[:8], 16) + ldb, x[11:] + " @ld.so") for x in out.splitlines() if len(x) > 11 and x[9] in "tTwWi"]
    s.sort()
    syms[b] = ([a for a, _ in s], [n for _, n in s])
    subprocess.run([perf, "record", "-q", "-F", "1999", "-o", f"/tmp/p-{b}", "--"] + Q[:1] + ["-perfmap"] + Q[1:] + [f"guest/{b}", "--test-threads", str(ncpu)], capture_output=True)
    rep = subprocess.run([perf, "report", "-i", f"/tmp/p-{b}", "--stdio", "--no-children", "--sort", "dso,sym", "-F", "sample,dso,sym", "-t", "|", "--percent-limit", "0"], capture_output=True, text=True).stdout
    print("RAW", "\nRAW ".join([l for l in rep.splitlines() if l and l[0] != "#"][:25]))
    fn, cat, ins = collections.Counter(), collections.Counter(), collections.Counter()
    for l in rep.splitlines():
        f = l.split("|")
        if len(f) < 3 or not f[0].strip().isdigit():
            continue
        pct, dso, sym = int(f[0].strip()), f[1].strip(), re.sub(r"^\[.\]\s*", "", f[2].strip())
        g = re.match(r"guest-0x([0-9a-f]+)", sym)
        if g:
            pc = int(g[1], 16)
            i = bisect.bisect_right(syms[b][0], pc) - 1
            name = syms[b][1][i] if i >= 0 else "?"
            print(f"PC {b} {pc:#x} {pct}")
            HOT[(b, pc)] += pct
            fn[name] += pct
            ins[(name, pc - syms[b][0][i] if i >= 0 else pc)] += pct
            cat["translated code"] += pct
        elif dso.startswith("[kernel"):
            cat["kernel"] += pct
        elif dso.startswith("perf-"):
            cat["other jit"] += pct
        else:
            fn["QEMU " + sym] += pct
            cat["QEMU"] += pct
    allp = sum(cat.values()) / 100
    for c in (fn, cat, ins):
        for k in c:
            c[k] /= allp
    print(f"PERF {part} {b}", " ".join(f"{k}={v:.1f}" for k, v in cat.most_common()), flush=True)
    for k, v in fn.most_common(70):
        print(f"FN {part} {b} {v:6.2f} {k[:150]}")
    for (k, o), v in ins.most_common(80):
        print(f"INS {part} {b} {v:6.2f} {k[:100]}+{o:#x}")


ld = "/usr/arm-linux-gnueabihf/lib/ld-linux-armhf.so.3"
tot = sum(HOT.values())
for (b, pc), n in HOT.most_common(400):
    if LDB[b] <= pc < LDB[b] + 0x40000 and n > tot / 2000:
        print(f"LDHOT {b} {pc - LDB[b]:#x} {100 * n / tot:.2f}%")
print(subprocess.run(["arm-linux-gnueabihf-objdump", "-d", "--start-address=0x9000", "--stop-address=0xb000", ld], capture_output=True, text=True).stdout)
