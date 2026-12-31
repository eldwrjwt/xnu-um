import importlib.util, os, subprocess, sys, tempfile
# rootfs: test of autologin.py's seed denylist (seed_denied / refuse_denied). Args: [DIR with autologin.py]
D = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("autologin", os.path.join(D, "autologin.py"))
al = importlib.util.module_from_spec(spec); spec.loader.exec_module(al)
n = fails = 0
def check(name, got, want):
    global n, fails
    n += 1
    if got != want:
        fails += 1; print("FAIL %s: got %r want %r" % (name, got, want))
base = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.abspath(__file__))))), "scratch", "rootfs")          # $WORK/scratch/rootfs (not /tmp, AGENTS.md)
os.makedirs(base, exist_ok=True)
t = tempfile.mkdtemp(prefix="seeddeny.", dir=base)
lf = os.path.join(t, "deny.txt")
with open(lf, "w") as f:
    f.write("# comment\nmtl2ac1 metald kill g45g\nus2 locked\n\n")
S = al.seed_denied
check("denied upper", [r for _, r, _ in S(["/m/ovl/mtl2ac1/upper"], lf)], ["mtl2ac1"])
check("denied host path", [r for _, r, _ in S(["/local/x/macos26/ovl/us2/upper/Library"], lf)], ["us2"])
check("allowed seed", S(["/m/ovl/alus-120000-seed/upper", "/m/layer/autologin-20261225-065220"], lf), [])
check("prefix is not a match", S(["/m/ovl/mtl2ac10/upper", "/m/ovl/us2x/upper"], lf), [])
check("missing list allows", S(["/m/ovl/mtl2ac1/upper"], os.path.join(t, "none.txt")), [])
check("reason kept", S(["/m/ovl/mtl2ac1/upper"], lf)[0][2], "metald kill g45g")
# the shipped list, through the command line: userseed from a kill root exits 2 before touching anything
r = subprocess.run([sys.executable, "-I", "-B", os.path.join(D, "autologin.py"), "userseed", os.path.join(t, "lay"),
                    "/m/ovl/mtl2ac4/upper", os.path.join(t, "rep.txt")], capture_output=True, text=True)
check("userseed refused rc", r.returncode, 2)
check("userseed refused msg", "REFUSED seed source /m/ovl/mtl2ac4/upper" in r.stdout, True)
check("nothing created", os.path.exists(os.path.join(t, "lay")) or os.path.exists(os.path.join(t, "rep.txt")), False)
r = subprocess.run([sys.executable, "-I", "-B", os.path.join(D, "autologin.py"), "webkitseed", os.path.join(t, "lay"),
                    "/m/ovl/ok-seed/upper,/m/ovl/mtl2ac2/upper", "/m/root"], capture_output=True, text=True)
check("webkitseed list refused rc", r.returncode, 2)
print("test_seeddeny: %d checks, %d failures" % (n, fails))
sys.exit(1 if fails else 0)
