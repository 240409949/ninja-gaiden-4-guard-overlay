import ctypes, ctypes.wintypes as w, struct, sys
from pymem import Pymem
k32=ctypes.WinDLL('kernel32',use_last_error=True)
class MBI(ctypes.Structure):
    _fields_=[('BaseAddress',ctypes.c_ulonglong),('AllocationBase',ctypes.c_ulonglong),
              ('AllocationProtect',w.DWORD),('__a1',w.DWORD),('RegionSize',ctypes.c_ulonglong),
              ('State',w.DWORD),('Protect',w.DWORD),('Type',w.DWORD),('__a2',w.DWORD)]
READ=(0x02,0x04,0x08,0x20,0x40,0x80)
pm=Pymem("NINJAGAIDEN4-Steam.exe"); base=pm.base_address
tgts=[int(x,16) for x in sys.argv[1:]]
pats={t:struct.pack('<Q',t) for t in tgts}
h=k32.OpenProcess(0x0410,False,pm.process_id)
mbi=MBI(); addr=0x10000; CH=8<<20
buf=ctypes.create_string_buffer(CH); got=ctypes.c_size_t(0)
res={t:[] for t in tgts}
while addr<0x7FFFFFFFFFFF:
    if not k32.VirtualQueryEx(ctypes.c_void_p(h),ctypes.c_void_p(addr),ctypes.byref(mbi),ctypes.sizeof(mbi)): break
    sz=mbi.RegionSize or 0x1000
    if mbi.State==0x1000 and (mbi.Protect&0xFF) in READ and not (mbi.Protect&0x100):
        off=0
        while off<sz:
            n=min(CH,sz-off)
            if k32.ReadProcessMemory(ctypes.c_void_p(h),ctypes.c_void_p(addr+off),buf,n,ctypes.byref(got)):
                ch=buf.raw[:got.value]
                for t,p in pats.items():
                    i=ch.find(p)
                    while i>=0:
                        res[t].append(addr+off+i); i=ch.find(p,i+1)
            off+=n
    addr+=sz
k32.CloseHandle(ctypes.c_void_p(h))
for t in tgts:
    print('0x%X 被 %d 处引用' % (t,len(res[t])))
    for a in res[t][:12]:
        tag=''
        if base<=a<base+0x3000000: tag='exe+0x%X'%(a-base)
        print('   0x%X %s'%(a,tag))
