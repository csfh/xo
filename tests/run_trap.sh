# Shared helper for running expected-trap processes under ptrace so SIGILL
# (or other fatal signals) is intercepted cleanly without invoking
# systemd-coredump (which fires desktop crash notifications).

run_trap() {
    python3 -c '
import ctypes, os, signal, sys
libc = ctypes.CDLL("libc.so.6")
PTRACE_TRACEME, PTRACE_CONT, PTRACE_KILL = 0, 7, 8
pid = os.fork()
if pid == 0:
    libc.ptrace(PTRACE_TRACEME, 0, 0, 0)
    os.execv(sys.argv[1], sys.argv[1:])
_, st = os.waitpid(pid, 0)
while os.WIFSTOPPED(st):
    sig = os.WSTOPSIG(st)
    if sig == signal.SIGTRAP:
        libc.ptrace(PTRACE_CONT, pid, 0, 0)
        _, st = os.waitpid(pid, 0)
        continue
    libc.ptrace(PTRACE_KILL, pid, 0, 0)
    os.waitpid(pid, 0)
    sys.exit(128 + sig)
sys.exit(os.waitstatus_to_exitcode(st))
' "$@"
}
