from pathlib import Path
import os,struct,sys,hashlib,json
def build_id():
    b=Path('/sys/kernel/notes').read_bytes()
    i=0
    while i+12<=len(b):
        a,c,t=struct.unpack_from('<III',b,i);i+=12
        name=b[i:i+a];i+=(a+3)&~3
        if name==b'GNU\0' and t==3:return b[i:i+c].hex()
        i+=(c+3)&~3
    raise ValueError('no GNU build ID')
