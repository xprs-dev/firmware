import sys
def img(seed, n):
    x=seed; out=bytearray()
    for i in range(n):
        x=(x*1103515245+12345)&0xffffffff
        # firmware-ish: long runs of structure
        out.append(((x>>16)&0x3f) if (i//64)%3 else (i&0xff))
    return out
a=img(1, 150000)
b=bytearray(a)
b[1000:1000]=b'XPRS new code '*40        # an insertion
for i in range(50000,50400): b[i]^=0x5a   # a changed region
b[120000:121000]=b''                     # a deletion
b+=b'tail of the new image'
open(sys.argv[1]+'/from.bin','wb').write(a); open(sys.argv[1]+'/to.bin','wb').write(b)
