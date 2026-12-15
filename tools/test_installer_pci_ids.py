#!/usr/bin/env python3
"""The optional GPU installers must find their card whatever order ioreg prints its properties in.

Each installer reads PCI ids with one awk program over `ioreg -r -c IOPCIDevice -l`. ioreg does not sort a device's
properties: on one GTX 970 machine vendor-id came before device-id in every block (#748), on a Ryzen 5600X / RTX 3060 Ti
the order changes from block to block. A program that only looks back from vendor-id misses every device printed the
other way round. This test takes the awk program out of each installer and runs it on blocks in both orders, with
other devices and a child entry around them."""
import pathlib, re, subprocess, sys

R = pathlib.Path(__file__).resolve().parents[1]
fails = 0


def arm(name, ok, detail=""):
    global fails
    print(("ok   " if ok else "FAIL ") + name + (f" ({detail})" if detail and not ok else ""))
    fails += not ok


def block(name, props, indent="  | |   "):
    lines = [f"  +-o {name}  <class IOPCIDevice, id 0x1, registered, matched, active, busy 0 (0 ms), retain 9>",
             "  | {"]
    lines += [f'{indent}"{k}" = <{v}>' for k, v in props]
    lines += ["  | }", "  | +-o child  <class IOService, id 0x2>", "  |   {", '  |     "IOClass" = "x"', "  |   }"]
    return "\n".join(lines)


def awk_program(path):
    s = path.read_text()
    m = re.search(r"ioreg -r -c IOPCIDevice -l \| awk -F'<\|>' '(.*?)'\)", s, re.S)
    assert m, f"no ioreg/awk detection in {path}"
    return m.group(1)


def run(prog, text):
    out = subprocess.run(["awk", "-F<|>", prog], input=text, capture_output=True, text=True, check=True).stdout
    return out.split()


OTHER = block("PXSX@0", [("vendor-id", "22100000"), ("device-id", "80140000"), ("class-code", "00000600")])
CASES = {
    # installer: (vendor-id as ioreg prints it, device-id, class-code)
    "package/legacyrm/install-legacyrm.sh": ("de100000", "c2130000", "00000300"),
    "package/kepler/install-kepler.sh": ("de100000", "c0110000", "00000300"),
    "package/snb/install-snb.sh": ("86800000", "26010000", "00000300"),
    "package/amdgcn/install-amdgcn.sh": ("02100000", "df670000", "00000300"),
    "package/inteligpu/install-inteligpu.sh": ("86800000", "62040000", "00000300"),
}

for rel, (ven, dev, cls) in CASES.items():
    prog = awk_program(R / rel)
    name = rel.split("/")[1]
    orders = {
        "device-id first": [("class-code", cls), ("device-id", dev), ("vendor-id", ven)],
        "vendor-id first": [("vendor-id", ven), ("class-code", cls), ("device-id", dev)],
        "device-id last": [("class-code", cls), ("vendor-id", ven), ("device-id", dev)],
    }
    for what, props in orders.items():
        # the card in the middle, and the card as the very last block of the output
        for where, text in (("between devices", OTHER + "\n" + block("GFX0@0", props) + "\n" + OTHER),
                            ("last block", OTHER + "\n" + block("GFX0@0", props))):
            got = run(prog, text)
            arm(f"{name}: {what}, {where}", got == [dev], f"got {got}")
    # a device of another vendor must not be reported, in either order
    for props in ([("vendor-id", "22100000"), ("device-id", dev), ("class-code", cls)],
                  [("device-id", dev), ("vendor-id", "22100000"), ("class-code", cls)]):
        got = run(prog, block("PXSX@0", props) + "\n" + block("GFX0@0", [("vendor-id", ven)]))
        arm(f"{name}: other vendor, and a block with no device-id, are skipped", got == [], f"got {got}")

# the Intel installer keeps only display-class devices
prog = awk_program(R / "package/inteligpu/install-inteligpu.sh")
got = run(prog, block("SBUS@1F,4", [("vendor-id", "86800000"), ("device-id", "a3a30000"), ("class-code", "00050c00")]))
arm("inteligpu: a non-display Intel device is skipped", got == [], f"got {got}")

sys.exit(1 if fails else 0)
