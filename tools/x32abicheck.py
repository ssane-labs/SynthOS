"""Fails when the x32 Windows subsystem calls a 64-bit kernel function whose parameters x32 code cannot pass as they
are: a pointer to a pointer, to a size_t or to a long (4 bytes in x32, 8 in the kernel). Such a function needs a
shim in arch/x86/64/w32abi.c and a line in arch/x86/64/x32.syms.

Also fails when a WINAPI function takes a parameter narrower than 4 bytes (BYTE, WORD, WCHAR, BOOLEAN...) by value:
a program's call arrives as 4 bytes whose high ones it need not clear, and x32 code takes them as already cleared.
Such a parameter is taken as a DWORD and narrowed in the body.

usage: x32abicheck.py   (run from the top of the tree)"""
import glob
import re
import sys

BAD = re.compile(r"\*\s*(const\s*)?\*|\bsize_t\s*\*|\blong\s*\*")
# callers that already pass the kernel's layout (arrays of KARR() elements)
CHECKED = {"ui_alert"}


def prototypes():
    found = {}
    headers = glob.glob("include/synth/*.h") + glob.glob("kernel/**/*.h", recursive=True)
    for path in [h for h in headers if "/win32/" not in h]:
        text = open(path, encoding="utf-8", errors="replace").read()
        text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
        text = re.sub(r"\{[^{}]*\}", ";", text)  # bodies of inline functions and struct definitions
        for decl in text.split(";"):
            decl = " ".join(decl.split())
            if "static inline" in decl or "typedef" in decl or "(*" in decl:
                continue
            m = re.search(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(([^()]*)\)\s*$", decl)
            if m and BAD.search(m.group(2)):
                found[m.group(1)] = path
    return found


NARROW = re.compile(r"^(const\s+)?(uint8_t|int8_t|BYTE|BOOLEAN|UCHAR|char|WORD|uint16_t|int16_t|short|WCHAR|bool|"
                    r"unsigned char|unsigned short|USHORT)\s+[A-Za-z_][A-Za-z0-9_]*$")
WINAPI_DEF = re.compile(r"\bWINAPI\s+\(?\s*\*?\s*([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)\s*\{")


def narrow_params():
    errors = []
    for path in sorted(glob.glob("kernel/win32/**/*.c", recursive=True)):
        text = open(path, encoding="utf-8", errors="replace").read()
        for m in WINAPI_DEF.finditer(text):
            for p in m.group(2).split(","):
                if NARROW.match(" ".join(p.split())):
                    line = text.count("\n", 0, m.start()) + 1
                    errors.append(f"{path}:{line}: {m.group(1)} takes '{p.strip()}': take a DWORD and narrow it in "
                                  "the body (x32 code trusts the high bytes a program leaves set)")
    return errors


def main():
    shims = {line.split()[0] for line in open("arch/x86/64/x32.syms") if line.strip()}
    risky = prototypes()
    errors = narrow_params()
    for path in sorted(glob.glob("kernel/win32/**/*.[ch]", recursive=True)):
        text = re.sub(r"/\*.*?\*/", " ", open(path, encoding="utf-8", errors="replace").read(), flags=re.S)
        for name in risky:
            if name not in shims and name not in CHECKED and re.search(r"(?<![A-Za-z0-9_])" + name + r"\s*\(", text):
                errors.append(f"{path}: calls {name} ({risky[name]}), which takes a pointer x32 code cannot pass; "
                              "add a shim to arch/x86/64/w32abi.c and arch/x86/64/x32.syms")
    for e in errors:
        print(e, file=sys.stderr)
    sys.exit(1 if errors else 0)


main()
