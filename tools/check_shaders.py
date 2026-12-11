"""Extracts the mod's HLSL from jc3reflex2.cpp and compiles every compute shader with fxc."""
import subprocess, sys, os
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
src = open(os.path.join(root, "src", "jc3reflex2.cpp"), encoding="utf-8").read()
start = src.index('static const char* kShaders = R"(') + len('static const char* kShaders = R"(')
end = src.index(')";', start)
hlsl = os.path.join(root, "build", "shaders.hlsl")
open(hlsl, "w").write(src[start:end])
fxc = r"C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe"
ok = True
for entry in ["csDepth", "csComposite", "csMask", "csInpaint", "csStencil", "csBlockInit", "csBlockGrow", "csSeedNear", "csBlockStats", "csDown"]:
    r = subprocess.run([fxc, "/nologo", "/T", "cs_5_0", "/E", entry, "/O3", hlsl, "/Fo", os.path.join(root, "build", entry + ".cso")], capture_output=True, text=True)
    msg = (r.stdout + r.stderr).strip()
    print(entry, "OK" if r.returncode == 0 else "FAILED", "" if r.returncode == 0 else msg)
    ok &= r.returncode == 0
sys.exit(0 if ok else 1)
