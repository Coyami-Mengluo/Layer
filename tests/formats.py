"""Synthetic test containers. All functions take bytes. No OS images are distributed."""
from pathlib import Path
import struct
import sys

def qcow2(blob, version=3):
    """Standalone standard-layout image for small test disks, sparse for zero clusters."""
    size=65536
    if not 512<=len(blob)<=size*(size//8) or len(blob)%512:
        raise ValueError("expected a small sector-aligned image")
    data=bytearray(5*size)
    # One header, refcount table, refcount block, L1 and L2.
    struct.pack_into('>IIQIIQIIQQIIQ',data,0,0x514649fb,version,0,0,16,len(blob),0,1,
                     3*size,size,1,0,0)
    if version==3:struct.pack_into('>QQQII',data,72,0,0,0,4,104)
    struct.pack_into('>Q',data,size,2*size)
    struct.pack_into('>Q',data,3*size,4*size|(1<<63))
    for i in range(0,len(blob),size):
        chunk=blob[i:i+size]
        if not any(chunk):continue
        struct.pack_into('>Q',data,4*size+8*(i//size),len(data)|(1<<63))
        data.extend(chunk.ljust(size,b'\x00'))
    for i in range(len(data)//size):struct.pack_into('>H',data,2*size+2*i,1)
    return data

def eltorito(blob):
    size=2048
    first=24
    if len(blob)!=1474560:raise ValueError("expected a 1.44 MB boot floppy")
    result=bytearray(first*size)+blob
    for i,tag in enumerate([1,0,255]):
        p=(16+i)*size
        result[p:p+7]=bytes([tag])+b'CD001\x01'
    p=16*size
    result[p+8:p+40]=b'LAYER'.ljust(32)
    result[p+40:p+72]=b'LAYER_LAB'.ljust(32)
    for off,v,fmt in ((80,len(result)//size,'I'),(120,1,'H'),(124,1,'H'),(128,size,'H'),(132,10,'I')):
        struct.pack_into('<'+fmt,result,p+off,v)
        struct.pack_into('>'+fmt,result,p+off+struct.calcsize(fmt),v)
    struct.pack_into('<I',result,p+140,19)
    struct.pack_into('>I',result,p+148,20)
    for j,endian in enumerate('<>'):
        struct.pack_into(endian+'BBIHBB',result,(19+j)*size,1,0,21,1,0,0)
    def record(name):
        b=bytearray(34);b[0]=34;b[25]=2;b[32]=1;b[33]=name
        for off,v in ((2,21),(10,2048)):
            struct.pack_into('<I',b,off,v);struct.pack_into('>I',b,off+4,v)
        b[28]=1;b[31]=1
        return b
    result[p+156:p+190]=record(0)
    result[21*size:21*size+68]=record(0)+record(1)
    p=17*size
    result[p+7:p+30]=b'EL TORITO SPECIFICATION'
    struct.pack_into('<I',result,p+71,22)
    p=22*size
    result[p]=1;result[p+30:p+32]=b'\x55\xaa'
    struct.pack_into('<H',result,p+28,-sum(struct.unpack_from('<16H',result,p))&65535)
    struct.pack_into('<BBHHHI',result,p+32,0x88,2,0,0,1,first)
    return result

if __name__=='__main__':
    folder=Path(__file__).resolve().parents[1]/'build'
    raw=(folder/'lab.img').read_bytes()
    (folder/'LayerLab.qcow2').write_bytes(qcow2(raw))
    (folder/'LayerLab.iso').write_bytes(eltorito(raw))
