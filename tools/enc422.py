# Minimal baseline JPEG encoder for the 4:2:2 test fixture tests/fixtures/geekdisp/c422.jpg
# (ffmpeg cannot write the Y 2x1 / chroma 1x1 layout TJpgDec supports).
# Minimal baseline JPEG encoder, 4:2:2 (Y 2x1, Cb/Cr 1x1), standard Annex K tables. Usage: enc422.py out.jpg W H
import math, sys
W, H = int(sys.argv[2]), int(sys.argv[3])
def px(x, y):  # test pattern
    return ((x * 255) // W, (y * 255) // H, ((x // 20 + y // 20) % 2) * 255)
QY = [16,11,10,16,24,40,51,61,12,12,14,19,26,58,60,55,14,13,16,24,40,57,69,56,14,17,22,29,51,87,80,62,
      18,22,37,56,68,109,103,77,24,35,55,64,81,104,113,92,49,64,78,87,103,121,120,101,72,92,95,98,112,100,103,99]
QC = [17,18,24,47,99,99,99,99,18,21,26,66,99,99,99,99,24,26,56,99,99,99,99,99,47,66,99,99,99,99,99,99] + [99]*32
ZZ = [0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
      35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63]
DC_L_B = [0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0]; DC_L_V = list(range(12))
DC_C_B = [0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0]; DC_C_V = list(range(12))
AC_L_B = [0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d]
AC_L_V = bytes.fromhex("01020300041105122131410613516107227114328191a1082342b1c11552d1f02433627282090a161718191a25262728292a3435363738393a434445464748494a535455565758595a636465666768696a737475767778797a838485868788898a92939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae1e2e3e4e5e6e7e8e9eaf1f2f3f4f5f6f7f8f9fa")
AC_C_B = [0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77]
AC_C_V = bytes.fromhex("000102031104052131061241510761711322328108144291a1b1c109233352f0156272d10a162434e125f11718191a262728292a35363738393a434445464748494a535455565758595a636465666768696a737475767778797a82838485868788898a92939495969798999aa2a3a4a5a6a7a8a9aab2b3b4b5b6b7b8b9bac2c3c4c5c6c7c8c9cad2d3d4d5d6d7d8d9dae2e3e4e5e6e7e8e9eaf2f3f4f5f6f7f8f9fa")
def codes(bits, vals):
    t = {}; code = 0; k = 0
    for l in range(1, 17):
        for _ in range(bits[l - 1]):
            t[vals[k]] = (code, l); code += 1; k += 1
        code <<= 1
    return t
HT = {'dl': codes(DC_L_B, DC_L_V), 'al': codes(AC_L_B, AC_L_V), 'dc': codes(DC_C_B, DC_C_V), 'ac': codes(AC_C_B, AC_C_V)}
C = [[(math.sqrt(0.125) if u == 0 else 0.5) * math.cos((2 * x + 1) * u * math.pi / 16) for x in range(8)] for u in range(8)]
def fdct(b):
    t = [[sum(C[u][x] * b[y * 8 + x] for x in range(8)) for u in range(8)] for y in range(8)]
    return [sum(C[v][y] * t[y][u] for y in range(8)) for v in range(8) for u in range(8)]
out = bytearray(); acc = 0; nb = 0
def bits(v, n):
    global acc, nb
    for i in range(n - 1, -1, -1):
        acc = (acc << 1) | ((v >> i) & 1); nb += 1
        if nb == 8:
            out.append(acc)
            if acc == 0xFF: out.append(0)
            acc = 0; nb = 0
def mag(v):
    n = 0 if v == 0 else abs(v).bit_length()
    return n, (v if v >= 0 else v + (1 << n) - 1)
def block(b, q, prev, dc, ac):
    f = fdct([v - 128 for v in b]); z = [int(round(f[ZZ[i]] / q[ZZ[i]])) for i in range(64)]
    n, m = mag(z[0] - prev); c, l = dc[n]; bits(c, l); bits(m, n)
    run = 0
    for i in range(1, 64):
        if z[i] == 0: run += 1; continue
        while run > 15: c, l = ac[0xF0]; bits(c, l); run -= 16
        n, m = mag(z[i]); c, l = ac[(run << 4) | n]; bits(c, l); bits(m, n); run = 0
    if run: c, l = ac[0]; bits(c, l)
    return z[0]
def ycc(x, y):
    x = min(x, W - 1); y = min(y, H - 1); r, g, b = px(x, y)
    return (0.299*r+0.587*g+0.114*b, 128-0.168736*r-0.331264*g+0.5*b, 128+0.5*r-0.418688*g-0.081312*b)
pY = pB = pR = 0
for my in range(0, H, 8):
    for mx in range(0, W, 16):
        for bx in (0, 8):
            pY = block([ycc(mx + bx + i % 8, my + i // 8)[0] for i in range(64)], QY, pY, HT['dl'], HT['al'])
        cb = [(ycc(mx + 2*(i % 8), my + i // 8)[1] + ycc(mx + 2*(i % 8) + 1, my + i // 8)[1]) / 2 for i in range(64)]
        cr = [(ycc(mx + 2*(i % 8), my + i // 8)[2] + ycc(mx + 2*(i % 8) + 1, my + i // 8)[2]) / 2 for i in range(64)]
        pB = block(cb, QC, pB, HT['dc'], HT['ac']); pR = block(cr, QC, pR, HT['dc'], HT['ac'])
if nb: bits((1 << (8 - nb)) - 1, 8 - nb)
def seg(m, d): return bytes([0xFF, m]) + (len(d) + 2).to_bytes(2, 'big') + d
hdr = b'\xff\xd8'
hdr += seg(0xDB, bytes([0]) + bytes(QY[ZZ[i]] for i in range(64)) + bytes([1]) + bytes(QC[ZZ[i]] for i in range(64)))
hdr += seg(0xC0, bytes([8]) + H.to_bytes(2, 'big') + W.to_bytes(2, 'big') + bytes([3, 1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 1]))
hdr += seg(0xC4, bytes([0x00] + DC_L_B + DC_L_V) + bytes([0x10] + AC_L_B) + AC_L_V +
           bytes([0x01] + DC_C_B + DC_C_V) + bytes([0x11] + AC_C_B) + AC_C_V)
hdr += seg(0xDA, bytes([3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0]))
open(sys.argv[1], 'wb').write(hdr + out + b'\xff\xd9')
