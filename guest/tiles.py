"""Build a small animated scene using the virtio-gpu / virgl v1 wire format.

No rendering code runs here. Positions, normals, UVs and indices are sent
to the guest GPU. Each frame the guest updates just five uniform vectors.
"""

import math
import struct

WIDTH, HEIGHT = 640, 480
FRAMES = 480


def image(code, delay=0):
    """A minimal 64-bit boot header and a private PCI driver with its scene data."""
    header = bytearray(1536)
    header[0x1F1] = 1
    header[510:512] = b"\x55\xaa"
    header[0x201] = 0x7f
    header[0x202:0x206] = b"HdrS"
    header[0x206:0x208] = b"\x0c\x02"
    header[0x211] = header[0x236] = 1
    return bytes(header) + code + scene(delay)


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def floats(*values):
    return struct.pack(f"<{len(values)}f", *values)


def request(op, body, ctx=0):
    return words(24 + len(body), op, 0, 0, 0, ctx, 0) + body


def cmd(op, payload, kind=0):
    assert len(payload) % 4 == 0 and len(payload) < 262144
    return words(op | (kind << 8) | (len(payload) << 14)) + payload


def shader(key, stage, text):
    data = text.strip().encode("ascii") + b"\x00"
    return cmd(1, words(key, stage, len(data), 192, 0) + data.ljust((len(data)+3) & -4,b"\x00"), 4)


def submit(data):
    return request(0x207, words(len(data), 0) + data, 1)


def geometry():
    vertices = bytearray()
    indices = []

    def point(x, y, z, normal, tint, u, v):
        base = len(vertices) // 64
        vertices.extend(floats(x,y,z,1, *normal,0, *tint,1, u,v,0,1))
        return base

    def join(a,b,n):
        for i in range(n):
            j = (i+1) % n
            indices.extend((a+i,a+j,b+i,b+i,a+j,b+j))

    # Three rounded, beveled slabs. Separate normals on the rim let the
    # moving key light travel across the bevels as the assembly turns.
    for y, tint in [(-.63,(.26,.45,.95)),(0,(.16,.79,.79)),(.63,(.68,.87,1.))]:
        previous = None
        span = 24
        for lift, inset, angle in [(-.105,.07,-90),(-.083,.016,-46),(-.043,0,0),
                                   (.043,0,0),(.083,.016,46),(.105,.07,90)]:
            ring = len(vertices)//64
            slope = math.radians(angle)
            for corner in range(4):
                sx,sz = [(1,1),(-1,1),(-1,-1),(1,-1)][corner]
                for step in range(6):
                    t = math.pi/2 * (corner+step/5)
                    c,s = math.cos(t),math.sin(t)
                    x,z = .76*sx+(.24-inset)*c, .76*sz+(.24-inset)*s
                    normal = (c*math.cos(slope),math.sin(slope),s*math.cos(slope))
                    point(x,y+lift,z,normal,tint,.5+.49*x,.5+.49*z)
            if previous is not None:
                join(previous,ring,span)
            if abs(angle)==90:
                center=point(0,y+lift,0,(0,1 if angle>0 else -1,0),tint,.5,.5)
                for i in range(span):
                    indices.extend((center,ring+i,ring+(i+1)%span))
            previous=ring
    return bytes(vertices),struct.pack(f"<{len(indices)}H",*indices)


def transform(step):
    t = step * math.tau/FRAMES
    yaw = .65+t
    tilt = .52+.26*math.sin(2*t)
    a,b,c,d = math.cos(yaw),math.sin(yaw),math.cos(tilt),math.sin(tilt)
    return floats(2.37*a,0,2.37*b,0,
                  3.16*d*b,3.16*c,-3.16*d*a,.12*math.sin(t),
                  c*b,-d,-c*a,0,
                  c*b,-d,-c*a,5.65,
                  .53*a-.38*b,.76,.53*b+.38*a,0)


def setup():
    vertices, indices = geometry()
    # Mirror a non-zero draw start in the buffer offset, as Mesa does.
    # Both applying it twice and ignoring it reach invalid vertex indices.
    indices = bytes([255])*12 + indices
    texels = bytearray()
    for y in range(16):
        for x in range(16):
            light = round(255-48*(x+y)/30)
            texels.extend((light,light,255,255))
    begin=request(0x200,words(0,0)+bytes(64),1)
    for key,target,fmt,bind,w,h in (
        (1,2,2,10,WIDTH,HEIGHT),
        (2,2,19,1,WIDTH,HEIGHT),
        (3,0,64,16,len(vertices),1),
        (4,0,64,32,len(indices),1),
        (5,2,67,8,16,16),
    ):
        begin+=request(0x204,words(key,target,fmt,bind,w,h,1,1,0,0,1 if target else 0,0))
        begin+=request(0x202,words(key,0),1)
    commands=bytearray()
    for key,w,h,stream in [(3,len(vertices),1,vertices),(4,len(indices),1,indices),(5,16,16,texels)]:
        commands+=cmd(9,words(key,0,0,0,0,0,0,0,w,h,1)+stream)
    commands+=cmd(1,words(11,1,2,0,0),8)+cmd(1,words(12,2,19,0,0),8)
    commands+=cmd(5,words(1,12,11))
    commands+=cmd(4,words(0)+floats(WIDTH/2,-HEIGHT/2,.5,WIDTH/2,HEIGHT/2,.5))
    commands+=cmd(1,words(13,7,0,0,0),3)+cmd(2,words(13),3)
    commands+=cmd(1,words(14,0,0,0,31,16,0,0,31,32,0,0,31,48,0,0,31),5)
    commands+=cmd(2,words(14),5)+cmd(6,words(64,0,3))+cmd(11,words(4,2,12))
    commands+=cmd(1,words(15,5,67,0,0,0x688),6)
    commands+=cmd(1,words(16,0x2212,0,0,0,0,0,0,0),7)
    commands+=cmd(10,words(1,0,15))+cmd(18,words(1,0,16))
    commands+=shader(17,0,"""
VERT
DCL IN[0..3]
DCL OUT[0], POSITION
DCL OUT[1], GENERIC[0]
DCL OUT[2], GENERIC[1]
DCL CONST[0..4]
DCL TEMP[0]
IMM[0] FLT32 {0.42, 0.74, 0.0, 1.0}
0: DP4 OUT[0].x, IN[0], CONST[0]
1: DP4 OUT[0].y, IN[0], CONST[1]
2: DP4 OUT[0].z, IN[0], CONST[2]
3: DP4 OUT[0].w, IN[0], CONST[3]
4: DP3_SAT TEMP[0], IN[1], CONST[4]
5: MAD TEMP[0], TEMP[0], IMM[0].yyyy, IMM[0].xxxx
6: MUL OUT[1].xyz, TEMP[0], IN[2]
7: MOV OUT[2], IN[3]
8: END
""")
    commands+=shader(18,1,"""
FRAG
DCL IN[0], GENERIC[0], PERSPECTIVE
DCL IN[1], GENERIC[1], PERSPECTIVE
DCL OUT[0], COLOR
DCL SAMP[0]
DCL SVIEW[0], 2D, FLOAT
DCL TEMP[0]
0: TEX TEMP[0], IN[1], SAMP[0], 2D
1: MUL OUT[0], IN[0], TEMP[0]
2: END
""")
    commands+=cmd(31,words(17,0))+cmd(31,words(18,1))
    begin+=submit(commands)
    begin+=request(0x103,words(0,0,WIDTH,HEIGHT,0,1))
    return begin+words(0),len(indices)//2-6,len(vertices)//64


def scene(delay=900000, variant=None):
    begin,n,points=setup()
    update=cmd(12,words(0,0)+transform(0))
    clear=cmd(7,words(7)+floats(.044,.065,.12,1.)+struct.pack("<d",1.)+words(0))
    draw=cmd(8,words(6,n,4,1,1,0,0,0,0,0,points-1,0))
    flush=request(0x104,words(0,0,WIDTH,HEIGHT,1,0))
    if variant:
        # Draw once to populate the host caches before replacing any data.
        begin=begin[:-4]+submit(update+clear+draw)+words(0)
        if variant in ("partial","bad-index"):
            vertex,indices=geometry()
            data=indices[:4] if variant=="partial" else words(0xffffffff)
            update+=cmd(9,words(4,0,0,0,0,12,0,0,4,1,1)+data)
            if variant=="partial":
                update+=cmd(9,words(3,0,0,0,0,64,0,0,8,1,1)+vertex[64:72])
        elif variant=="copy-index":
            # Copy the invalid sentinel at the head of the index buffer over
            # the first pair of valid indices after the cached draw.
            update+=cmd(17,words(4,0,12,0,0,4,0,0,0,0,4,1,1))
        elif variant=="packed":
            # Offset vertices by one and compensate with baseVertex=-1.
            _,indices=geometry()
            shifted=b"".join(struct.pack("<H",i+1) for (i,) in struct.iter_unpack("<H",indices))
            update+=cmd(9,words(4,0,0,0,0,12,0,0,len(shifted),1,1)+shifted)
            draw=cmd(8,words(6,n,4,1,1,0xffffffff,0,0,0,0,points-1,0))
        elif variant in ("depth","feedback"):
            if variant=="depth":
                update+=cmd(5,words(1,0,11))
            update+=cmd(1,words(20,2,19,0,0,0xa00),6)+cmd(10,words(1,0,20))
        else:
            raise ValueError(variant)
    return (begin+submit(update+clear+draw)+flush+words(0,FRAMES,delay)
            + b"".join(transform(i+1) for i in range(FRAMES)))
