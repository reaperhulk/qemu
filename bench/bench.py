"""Time several qemu-arm builds on the same guest tests, alternating; user+system CPU seconds."""
import json, os, re, resource, subprocess, sys
T = {"sha512": ("verified_garbage", "hashes::sha512::tests::incremental"),
     "rsav": ("tests", "wycheproof::rsa_pkcs1_sig::rsa_signature_test"),
     "rsas": ("tests", "wycheproof::rsa_pkcs1_enc::rsa_pkcs1_test"),
     "oaep": ("tests", "wycheproof::rsa_oaep::rsa_oaep_every_pair"),
     "dsa": ("verified_garbage", "dsa::tests::cavp_signatures_0"),
     "shkeygen": ("tests", "acvp::slhdsa_shake_128s::keygen"),
     "sha1": ("tests", "wycheproof::pbkdf2_sha1::pbkdf2_hmac_sha1_vectors"),
     "bp512": ("tests", "rfc7027::brainpoolp512r1_ecdsa::ecdsa_and_invalid_keys"),
     "sm4": ("tests", "draft_ribose_sm4::sm4_ecb::repeated_example_6_encrypt"),
     "scrypt": ("tests", "rfc7914::rfc7914_vectors"),
     "p521": ("tests", "wycheproof::ecdh_p521::ecdh_secp521r1_ecpoint_test"),
     "x448": ("tests", "rfc7748::x448::iterated"),
     "shsig": ("tests", "acvp::slhdsa_shake_128s::siggen")}
Q = sys.argv[1].split(",")
part = re.search(r"CPU part\s*: (\S+)", open("/proc/cpuinfo").read())[1]
v3 = part == "0xd84"
print("CPU part", part, "cores", os.cpu_count(), flush=True)

def run(q, b, args):
    u = resource.getrusage(resource.RUSAGE_CHILDREN)
    p = subprocess.run([f"qemu/{q}", "-L", "/usr/arm-linux-gnueabihf", os.path.abspath(f"guest/{b}"), *args],
                       capture_output=True, text=True, cwd=None, env=dict(os.environ))
    v = resource.getrusage(resource.RUSAGE_CHILDREN)
    m = re.search(r"test result: ok\. (\d+) passed", p.stdout)
    if p.returncode or not m or m[1] == "0":
        sys.exit(f"FAIL {q} {b} {args}\n{p.stdout[-1500:]}{p.stderr[-800:]}")
    return v.ru_utime + v.ru_stime - u.ru_utime - u.ru_stime

res = {}
for r in range(7 if v3 else 4):
    for n, (b, t) in T.items():
        for q in Q if r % 2 == 0 else Q[::-1]:
            res.setdefault((n, q), []).append(run(q, b, ["--exact", t, "--test-threads", "1"]))
for n in T:
    print(f"ONE {part} {n:9}", " ".join(f"{q} {min(res[n, q]):.2f} {min(res[n, q]) / min(res[n, Q[0]]):.3f}" for q in Q), flush=True)
if v3 or sys.argv[2] in ("1", "2", "3", "4"):
    tot = {}
    S = Q
    for r in range(3):
        for q in S if r % 2 == 0 else S[::-1]:
            tot.setdefault(q, []).append(sum(run(q, b, ["--test-threads", str(os.cpu_count())]) for b in ("tests", "verified_garbage")))
    for q in S:
        print(f"SUITE {part} {q}", sorted(round(x, 1) for x in tot[q]), f"{sorted(tot[q])[1] / sorted(tot[S[0]])[1]:.3f}", flush=True)
