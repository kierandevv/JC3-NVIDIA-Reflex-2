import sys, bisect, pefile, capstone, pickle, os
EXE=r"D:\SteamLibrary\steamapps\common\Just Cause 3\JustCause3.exe"
pe=pefile.PE(EXE, fast_load=True); pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXCEPTION']])
data=open(EXE,'rb').read(); base=pe.OPTIONAL_HEADER.ImageBase
funcs=sorted((e.struct.BeginAddress,e.struct.EndAddress) for e in pe.DIRECTORY_ENTRY_EXCEPTION)
starts=[f[0] for f in funcs]
md=capstone.Cs(capstone.CS_ARCH_X86,capstone.CS_MODE_64); md.detail=False
def func_of(rva):
    i=bisect.bisect_right(starts,rva)-1
    # chained unwind entries split functions; walk back while previous entry ends exactly at this start
    b,e=funcs[i]
    return b,e
def dis(rva,mark=None,maxn=4000):
    b,e=func_of(rva)
    off=pe.get_offset_from_rva(b); code=data[off:off+(e-b)]
    out=[f"function {base+b:#x} .. {base+e:#x} ({e-b} bytes)"]
    for ins in md.disasm(code,base+b):
        m=' <==' if mark and ins.address+ins.size==base+mark else ''
        out.append(f"  {ins.address:#x}: {ins.mnemonic} {ins.op_str}{m}")
        if len(out)>maxn: break
    return '\n'.join(out)
if __name__=='__main__':
    for a in sys.argv[1:]:
        r=int(a,16); r = r-base if r>=base else r
        print(dis(r,mark=r))

def raw(va, n):
    rva=va-base; off=pe.get_offset_from_rva(rva); code=data[off:off+n]
    return '\n'.join(f"  {i.address:#x}: {i.mnemonic} {i.op_str}" for i in md.disasm(code,va))
