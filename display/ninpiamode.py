#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# ninpiamode.py — Clean-room EDID timing parser & DCN 3.1.4 HDMI 2.0 / USB-C DP plan generator.
# hdmimode.py <edid.bin> <outdir> [WxH[@Hz]]: pick the monitor's mode from its EDID and write the register plans for it
# (signal.txt, signal_pre.txt, signal_link.txt, plane.txt, audio.txt; dmubboot run) plus mode.txt, the arguments for
# `fb1cfg online <edid> mode ...`, and (for HDMI) pclk_mhz.txt / scdc.txt.
# The plans are the captured 2560x1440@60 ones (plan_signal, plan_plane6, plan_audio) with the mode's numbers put in.
# For the captured mode itself nothing changes. Any other mode gets the request settings the firmware (GOP) uses on
# the panel's pipe (TTU off, no DLG timing parameters), since Linux's DLG values are computed per mode by DML.
# Supports 8 bpc RGB HDMI 1.4 (<= 340 MHz) and HDMI 2.0 (> 340..600 MHz when sink HF-VSDB advertises SCDC + TMDS > 340 MHz).
import sys, os, math
HERE = os.path.dirname(os.path.abspath(__file__))
MAXCLK = 340000

def dtd(d):
    pclk = (d[0] | d[1] << 8) * 10
    if not pclk: return None
    ha = d[2] | (d[4] >> 4) << 8; hb = d[3] | (d[4] & 15) << 8; va = d[5] | (d[7] >> 4) << 8; vb = d[6] | (d[7] & 15) << 8
    hso = d[8] | (d[11] >> 6) << 8; hsw = d[9] | ((d[11] >> 4) & 3) << 8
    vso = (d[10] >> 4) | ((d[11] >> 2) & 3) << 4; vsw = (d[10] & 15) | (d[11] & 3) << 4
    if d[17] & 0x80 or not (ha and va and hb and vb and hsw and vsw): return None   # interlaced or broken
    pos = (d[17] & 0x18) == 0x18
    return dict(pclk=pclk, ha=ha, va=va, ht=ha + hb, vt=va + vb, hss=ha + hso, hse=ha + hso + hsw, vss=va + vso, vse=va + vso + vsw,
                hpos=1 if pos and d[17] & 2 else 0, vpos=1 if pos and d[17] & 4 else 0)

def modes(e):
    out = []
    for o in range(54, 126, 18):
        m = dtd(e[o:o + 18])
        if m: out.append(m)
    for b in range(1, len(e) // 128):
        x = e[b * 128:(b + 1) * 128]
        if x[0] != 2 or x[2] < 4: continue          # CTA-861 extension: detailed timings from its offset on
        for o in range(x[2], 127 - 17, 18):
            m = dtd(x[o:o + 18])
            if m: out.append(m)
    return out

FHD = dict(pclk=148500, ha=1920, va=1080, ht=2200, vt=1125, hss=2008, hse=2052, vss=1084, vse=1089, hpos=1, vpos=1)
QHD = dict(pclk=244800, ha=2560, va=1440, ht=2720, vt=1500, hss=2608, hse=2640, vss=1443, vse=1448, hpos=1, vpos=0)

# Standard CTA-861 timings for VIC fallback / high-refresh selection when not duplicated as a DTD
VIC_MODES = {
    4:  dict(pclk=74250,  ha=1280, va=720,  ht=1650, vt=750,  hss=1390, hse=1430, vss=725,  vse=730,  hpos=1, vpos=1),
    16: dict(pclk=148500, ha=1920, va=1080, ht=2200, vt=1125, hss=2008, hse=2052, vss=1084, vse=1089, hpos=1, vpos=1),
    31: dict(pclk=148500, ha=1920, va=1080, ht=2640, vt=1125, hss=2448, hse=2492, vss=1084, vse=1089, hpos=1, vpos=1),
    63: dict(pclk=297000, ha=1920, va=1080, ht=2200, vt=1125, hss=2008, hse=2052, vss=1084, vse=1089, hpos=1, vpos=1),
    64: dict(pclk=297000, ha=1920, va=1080, ht=2640, vt=1125, hss=2448, hse=2492, vss=1084, vse=1089, hpos=1, vpos=1),
    93: dict(pclk=297000, ha=3840, va=2160, ht=5500, vt=2250, hss=5116, hse=5204, vss=2168, vse=2178, hpos=1, vpos=1),
    94: dict(pclk=297000, ha=3840, va=2160, ht=5280, vt=2250, hss=4896, hse=4984, vss=2168, vse=2178, hpos=1, vpos=1),
    95: dict(pclk=297000, ha=3840, va=2160, ht=4400, vt=2250, hss=4016, hse=4104, vss=2168, vse=2178, hpos=1, vpos=1),
    96: dict(pclk=594000, ha=3840, va=2160, ht=5280, vt=2250, hss=4896, hse=4984, vss=2168, vse=2178, hpos=1, vpos=1),
    97: dict(pclk=594000, ha=3840, va=2160, ht=4400, vt=2250, hss=4016, hse=4104, vss=2168, vse=2178, hpos=1, vpos=1),
}

def hz(m): return m['pclk'] * 1000 / (m['ht'] * m['vt'])

def hdmi20_caps(e):
    max_tmds = 0
    scdc = False
    for b in range(1, len(e) // 128):
        x = e[b * 128:(b + 1) * 128]
        if x[0] != 2 or x[2] < 4: continue
        i = 4
        while i < x[2]:
            tag, n = x[i] >> 5, x[i] & 31
            data = x[i + 1:i + 1 + n]
            if tag == 3 and n >= 6 and data[:3] == b'\xd8\x5d\xc4':
                max_tmds = max(max_tmds, data[4] * 5000)
                if data[5] & 0x80:
                    scdc = True
            i += 1 + n
    return max_tmds, scdc

def cta_vic_modes(e):
    out = []
    for b in range(1, len(e) // 128):
        x = e[b * 128:(b + 1) * 128]
        if x[0] != 2 or x[2] < 4: continue
        i = 4
        while i < x[2]:
            tag, n = x[i] >> 5, x[i] & 31
            if tag == 2:
                for raw in x[i + 1:i + 1 + n]:
                    vic = raw & 0x7f
                    if vic in VIC_MODES:
                        out.append(dict(VIC_MODES[vic]))
            i += 1 + n
    return out

def pick(e, want):      # want: (width, height, refresh or None)
    dtd_ms = modes(e)
    all_ms = list(dtd_ms)
    seen = {(m['ha'], m['va'], round(hz(m))) for m in all_ms}
    for vm in cta_vic_modes(e):
        k = (vm['ha'], vm['va'], round(hz(vm)))
        if k not in seen:
            seen.add(k)
            all_ms.append(vm)
    ok = [m for m in all_ms if m['pclk'] <= MAXCLK and m['ha'] <= 4096 and m['va'] <= 2304]
    has_qhd_panel = any(m['ha'] >= 2560 and m['va'] >= 1440 for m in all_ms)
    if want:
        hit = [m for m in ok if (m['ha'], m['va']) == want[:2] and (want[2] is None or abs(hz(m) - want[2]) < 1)]
        if hit: return hit[0]
        if want[:2] == (2560, 1440) and (want[2] is None or abs(want[2] - 60) < 1) and has_qhd_panel and QHD['pclk'] <= MAXCLK:
            return dict(QHD)
    if dtd_ms and dtd_ms[0] in ok:
        return dtd_ms[0]   # monitor's preferred timing when it fits within MAXCLK
    if has_qhd_panel and not any(m['ha'] >= 2560 and m['va'] >= 1440 and hz(m) >= 50 for m in ok) and QHD['pclk'] <= MAXCLK:
        ok.append(dict(QHD))
    if not ok: return FHD
    return max(ok, key=lambda m: (1 if hz(m) >= 50 else 0, m['ha'] * m['va'], m['pclk']))

# The audio endpoint of the HDMI port (AZF0ENDPOINT1: index 0x384c, data 0x384d), as Linux's dce_audio sets it at
# every enable: what the sink can play (from the EDID's CTA block) and its name, for the HD-audio codec's ELD. Without
# it the codec reports no monitor. Returns the plan lines for before the link comes up and for after, or None when the
# EDID announces no audio.
def audio_endpoint(e, dp=False):
    sad = None; spk = 1; basic = False
    for b in range(1, len(e) // 128):
        x = e[b * 128:(b + 1) * 128]
        if x[0] != 2: continue
        basic = basic or bool(x[3] & 0x40)
        i = 4
        while i < x[2]:
            tag, n = x[i] >> 5, x[i] & 31
            if tag == 1:
                for j in range(i + 1, i + 1 + n - 2, 3):
                    if x[j] >> 3 & 15 == 1 and (sad is None or (x[j] & 7) > (sad[0] & 7)): sad = x[j:j + 3]   # LPCM, most channels
            elif tag == 4 and n >= 1: spk = x[i + 1] & 0x7f or 1
            i += 1 + n
    if sad is None and not basic: return None
    if sad is None: sad = bytes([0x09, 0x07, 0x07])      # basic audio: 2-channel LPCM, 32/44.1/48 kHz, 16/20/24 bit
    name = b''
    for o in range(54, 126, 18):
        if e[o:o + 3] == b'\0\0\0' and e[o + 3] == 0xfc: name = e[o + 5:o + 18].split(b'\n')[0].rstrip()
    name = name[:16]
    # Endpoint 1 for both ports (Linux gave the USB-C DP encoder endpoint 2): VoodooHDA plays to the codec pin of
    # endpoint 1 whatever port the monitor is on, and through endpoint 2 the monitor stayed silent (2026-11-15).
    ir = 0x384c
    w = lambda idx, val, note='': ['w %x %x AZF0ENDPOINT_INDEX' % (ir, idx), 'w %x %x AZF0ENDPOINT_DATA %s' % (ir + 1, val, note)]
    pre = ['# audio endpoint 1: sink capabilities and name (from the EDID)']
    for v in (0x80000001, 1, 0, 1): pre += w(0x54, v, 'hot plug control')
    pre += w(0x25, (0x20000 if dp else 0x10000) | spk, 'speaker allocation, ' + ('DP' if dp else 'HDMI')) + w(0x27, 0)
    pre += w(0x28, (sad[0] & 7) | sad[1] << 8 | sad[2] << 16 | sad[1] << 24, 'LPCM: channels - 1, rates, sample sizes')
    for idx in (0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x31, 0x32, 0x33, 0x35): pre += w(idx, 0)
    pre += w(0x38, 1) + w(0x37, 0) + w(0x37, 0)
    pre += w(0x3a, e[8] | e[9] << 8 | e[10] << 16 | e[11] << 24, 'manufacturer, product') + w(0x3b, len(name) + 1 if name else 0)
    pre += w(0x3c, 0x5558859e, 'port id') + w(0x3d, 0x0d989449)
    padded = name + bytes(20 - len(name))
    for k in range(5): pre += w(0x3e + k, int.from_bytes(padded[k * 4:k * 4 + 4], 'little'), 'name')
    post = ['# audio endpoint on (after the link is up)'] + w(0x54, 0x10) + w(0x54, 0x80000001) + w(0x54, 0x80000000)
    return pre, post

# Display pipe 2 (USB-C DisplayPort while the HDMI port holds pipe 1, Head 2/3 external pipe): the pipe-1 registers of the
# geo / dlg / dpm tables below and their pipe-2 counterparts (from the Linux capture with three displays, 2026-11-15).
P2 = {0x15a: 0x15b, 0x506a: 0x50ea, 0x506c: 0x50ec, 0x506b: 0x50eb, 0x506d: 0x50ed, 0x506f: 0x50ef, 0x5071: 0x50f1, 0x5070: 0x50f0,
      0x5077: 0x50f7, 0x5076: 0x50f6, 0x5078: 0x50f8, 0x39ee: 0x39ef, 0x50c6: 0x5146, 0x50c7: 0x5147, 0x50c8: 0x5148, 0x4d70: 0x4dca,
      0x3ba3: 0x3c7f, 0x3b8f: 0x3c6b, 0x433d: 0x44a8, 0x433e: 0x44a9, 0x3b86: 0x3c62, 0x3b8a: 0x3c66, 0x3b88: 0x3c64, 0x3b8c: 0x3c68,
      0x3b8d: 0x3c69, 0x3bc5: 0x3ca1, 0x3bc6: 0x3ca2, 0x3bc7: 0x3ca3, 0x3bc8: 0x3ca4, 0x3bc9: 0x3ca5, 0x3bca: 0x3ca6, 0x3bcc: 0x3ca8,
      0x3be0: 0x3cbc, 0x3be1: 0x3cbd, 0x3be2: 0x3cbe, 0x3be3: 0x3cbf, 0x3be4: 0x3cc0, 0x3be6: 0x3cc2, 0x3be7: 0x3cc3, 0x3be9: 0x3cc5,
      0x3bea: 0x3cc6, 0x3beb: 0x3cc7, 0x3bec: 0x3cc8, 0x3bed: 0x3cc9, 0x3bee: 0x3cca, 0x3bef: 0x3ccb, 0x3bf2: 0x3cce, 0x3bf3: 0x3ccf,
      0x3bf6: 0x3cd2, 0x3bf7: 0x3cd3, 0x3bf9: 0x3cd5, 0x145: 0x149, 0x146: 0x14a}

# Display pipe 3 (second USB-C DisplayPort on DIG3/DP3, head 3): verified from DCN 3.1.4 dcn_3_1_4_offset.h.
P3 = {**P2,
      0x15a: 0x15c, 0x145: 0x14d, 0x146: 0x14e,
      0x39ee: 0x39f0, 0x4d70: 0x4e24, 0x433d: 0x4613, 0x433e: 0x4614,
      **{k: v + 0x80 for k, v in P2.items() if 0x50e0 <= v <= 0x5150},
      **{k: v + 0xdc for k, v in P2.items() if 0x3c50 <= v <= 0x3cf0}}

def gen(m, outdir, edid=b'', dp=None, pipe=1, dp_port=2):
    captured = not os.environ.get('HDMIMODE_FORCE') and (m['pclk'], m['ha'], m['va'], m['ht'], m['vt'], m['hss'], m['hse'], m['vss'], m['vse']) == (244800, 2560, 1440, 2720, 1500, 2608, 2640, 1443, 1448)
    ha, va, ht, vt, pclk = m['ha'], m['va'], m['ht'], m['vt'], m['pclk']
    hsw = m['hse'] - m['hss']; hbe = ht - m['hss']          # sync width; sync + back porch (blank end, counted from sync start)
    vsw = m['vse'] - m['vss']; vbe = vt - m['vss']
    pitch = (ha + 63) & ~63
    vstart = 13; fp2 = max(0, vstart - vbe)
    dlg = {0x3b8d: 0x300, 0x3bc5: 0x55, 0x3bc6: 0, 0x3bc7: 0xe3000a64, 0x3bc8: 0x8000000, 0x3bc9: 0, 0x3bca: 0, 0x3bcc: 0,
           0x3be0: vbe << 16 | min(0x3ff, hbe * 24000 // pclk), 0x3be1: 0, 0x3be2: 0, 0x3be3: 0, 0x3be4: 0x28080000, 0x3be6: 0x301, 0x3be7: 0,
           0x3be9: 0, 0x3bea: 0, 0x3beb: 0, 0x3bec: 0, 0x3bed: 0, 0x3bee: 0, 0x3bef: 0, 0x3bf2: 0, 0x3bf3: 0, 0x3bf6: 0, 0x3bf7: 0, 0x3bf9: 0}
    geo = {0x15a: lambda o: 0xff0000 | min(255, math.ceil(pclk / 584000 * 255) + 6),   # DPP clock >= pixel clock (display clock ~584 MHz)
           0x506a: lambda o: ht - 1, 0x506c: lambda o: hsw << 16, 0x506b: lambda o: hbe << 16 | (hbe + ha), 0x506d: lambda o: 0 if m['hpos'] else 1,
           0x506f: lambda o: vt - 1, 0x5071: lambda o: vt - 1 if o else 0, 0x5070: lambda o: vt - 1 if o else 0,
           0x5077: lambda o: vsw << 16, 0x5076: lambda o: vbe << 16 | (vbe + va), 0x5078: lambda o: 0 if m['vpos'] else 1,
           0x39ee: lambda o: (o & 0x80000000) | (vbe + va) << 16 | fp2,
           0x50c6: lambda o: vstart, 0x50c7: lambda o: math.ceil(pclk / 2000) << 16 | ht // 4, 0x50c8: lambda o: math.ceil(pclk * 0.61 / 1000),
           0x4d70: lambda o: ha << 16 | va, 0x3ba3: lambda o: pitch - 1,
           0x16d: lambda o: pclk * 10, 0x5668: lambda o: pclk << 12, 0x566a: lambda o: pclk << 12, 0x566c: lambda o: pclk << 12,
           0x5654: lambda o: (o | 0x6) if pclk > 340000 else (o & ~0x6),
           0x3b8f: lambda o: {0xf001b: 0xe1011, 0xf001a: 0xe1010}.get(o, o), 0x565b: lambda o: 3 if o == 0x3003 else o}
    for r in (0x433d, 0x433e, 0x3b86, 0x3b8a, 0x3b88, 0x3b8c): geo[r] = lambda o: va << 16 | ha
    for r, v in dlg.items(): geo[r] = (lambda v: lambda o: v)(v)
    for src, dst in (('plan_signal.txt', 'signal.txt'), ('plan_plane6.txt', 'plane.txt'), ('plan_audio.txt', 'audio.txt')):
        lines = open(os.path.join(HERE, src)).read().split('\n'); out = []; avi = -1
        for ln in lines:
            f = ln.split()
            if captured or not f or f[0] not in ('w', 'd'): out.append(ln); continue
            if f[0] == 'd':
                w0 = int(f[1], 16); w1 = int(f[2], 16)
                if w0 & 0xffffffff == 0x10000280 and w0 >> 32: w0 = (pclk * 10) << 32 | 0x10000280            # SET_PIXEL_CLOCK, 100 Hz units
                elif w0 & 0xffffffff == 0x0c000080: w1 = pclk // 10                                           # DIGx encoder control, 10 kHz
                elif w0 == 0x040301013c000180: w1 = (w1 & ~0xffff) | pclk // 10                               # transmitter enable
                out.append('d %016x %x' % (w0, w1) if f[0] == 'd' and w1 < 1 << 32 else 'd %016x %016x' % (w0, w1)); continue
            reg = int(f[1], 16); old = int(f[2], 16); new = old
            if reg == 0x5628: avi = 0 if old == 0 else -1
            elif reg == 0x5629 and avi >= 0:                 # the AVI infoframe: bar fields carry the totals + 1, then the checksum
                if avi == 0: pkt = [None] * 5
                if avi < 5:
                    pkt[avi] = old
                    if avi == 3: new = vt + 1
                    if avi == 4: new = ht + 1
                    pkt[avi] = new
                    if avi == 4:
                        body = [pkt[0] & 0xff, pkt[0] >> 8 & 0xff, pkt[0] >> 16 & 0xff] + [pkt[1] >> 8 & 0xff, pkt[1] >> 16 & 0xff, pkt[1] >> 24]
                        for w in pkt[2:]: body += [w & 0xff, w >> 8 & 0xff, w >> 16 & 0xff, w >> 24]
                        cs = (-sum(body)) & 0xff
                        for i in range(len(out) - 1, -1, -1):          # the word with the checksum was written three lines back
                            g = out[i].split()
                            if len(g) > 2 and g[1] == '5629' and int(g[2], 16) == pkt[1]:
                                out[i] = 'w 5629 %x %s' % ((pkt[1] & ~0xff) | cs, ' '.join(g[3:])); break
                avi += 1
            elif reg in geo: new = geo[reg](old)
            out.append('w %x %x %s' % (reg, new & 0xffffffff, ' '.join(f[3:])))
        open(os.path.join(outdir, dst), 'w').write('\n'.join(out))
        if dst == 'signal.txt':
            split_idx = next((idx for idx, ln in enumerate(out) if ln.strip() == '# phase 6_link_enable'), None)
            if split_idx is not None:
                open(os.path.join(outdir, 'signal_pre.txt'), 'w').write('\n'.join(out[:split_idx]) + '\n')
                open(os.path.join(outdir, 'signal_link.txt'), 'w').write('\n'.join(out[split_idx:]) + '\n')
    if dp:      # DisplayPort on the USB-C port: the DP templates with the same geometry, DP DTO, MSA and M/N for the link rate
        lanes, rate = dp
        fixed = captured and rate == 0x14 and lanes == 2 and pipe != 3 and dp_port == 2
        tpl = 'plan_dp_%s.txt'
        if pipe == 2:     # the same tables at the pipe-2 addresses; HUBP2_DCHUBP_CNTL with VTG_SEL 2 (TTU off for other modes)
            geo = {P2.get(r, r): f for r, f in geo.items() if r not in (0x16d, 0x5668, 0x566a, 0x566c, 0x565b)}
            geo[0x3c6b] = lambda o: {0xf002b: 0xe1021, 0xf002a: 0xe1020}.get(o, o)
            tpl = 'plan_dp2_%s.txt'
        elif pipe == 3:
            geo = {P3.get(r, r): f for r, f in geo.items() if r not in (0x16d, 0x5668, 0x566a, 0x566c, 0x565b)}
            geo[0x3d47] = lambda o: {0xf003b: 0xe1031, 0xf003a: 0xe1030}.get(o, o)
            tpl = 'plan_dp3_%s.txt'
        dpm = {0x145: pclk * 1000, 0x146: 598874000,                      # DP DTO: pixel clock over the 598.874 MHz reference, in Hz
               0x580c: ht << 16 | vt, 0x580d: hbe << 16 | vbe,
               0x580e: (0 if m['hpos'] else 1) << 31 | hsw << 16 | (0 if m['vpos'] else 1) << 15 | vsw, 0x580f: ha << 16 | va,
               0x57d2: round(32768 * pclk / (rate * 27000)), 0x57cb: lanes - 1}
        pmap = P3 if pipe == 3 else (P2 if pipe == 2 else {})
        if pmap: dpm = {pmap.get(r, r): v for r, v in dpm.items()}
        if dp_port == 3:
            dpm = {(r + 0x100 if r in (0x580c, 0x580d, 0x580e, 0x580f, 0x57d2, 0x57cb) else r): v for r, v in dpm.items()}
        for src, dst in ((tpl % 'pre', 'dp_pre.txt'), (tpl % 'post', 'dp_post.txt'), (tpl % 'plane', 'dp_plane.txt')):
            out = []
            for ln in open(os.path.join(HERE, src)).read().split('\n'):
                f = ln.split()
                if fixed or not f or f[0] != 'w': out.append(ln); continue
                reg = int(f[1], 16); old = int(f[2], 16)
                new = dpm[reg] if reg in dpm else geo[reg](old) if reg in geo and not (captured and pipe != 3) else old
                out.append('w %x %x %s' % (reg, new & 0xffffffff, ' '.join(f[3:])))
            open(os.path.join(outdir, dst), 'w').write('\n'.join(out))
        ep = audio_endpoint(edid, True) if len(edid) >= 256 else None
        if ep:      # DP audio as Linux sets it: audio DTO1 from the DP reference clock, AFMT2/3 fed by endpoint 1, DP secondary data packets
            af = 0x100 if dp_port == 3 else 0
            an = '3' if dp_port == 3 else '2'
            a = ['# DP audio: audio DTO1 (48 kHz family over the 598.874 MHz DP reference), AFMT' + an, 'w 3521 0 DCCG_AUDIO_DTBCLK_DTO_PHASE', 'w 3522 0 DCCG_AUDIO_DTBCLK_DTO_MODULO',
                 'w 16b 100030 DCCG_AUDIO_DTO_SOURCE', 'w 16b 100010 DCCG_AUDIO_DTO_SOURCE', 'w 16f 5b6184 DCCG_AUDIO_DTO1_MODULE', 'w 16e 3a980 DCCG_AUDIO_DTO1_PHASE',
                 'w %x 1 AFMT%s_AFMT_AUDIO_SRC_CONTROL' % (0x5745 + af, an), 'w %x 300 AFMT%s_AFMT_AUDIO_PACKET_CONTROL2' % (0x5735 + af, an)]
            b = ['# DP audio on: secondary data packets (audio stream, timestamp, info frame)', 'w %x 1 DIG%s_AFMT_CNTL' % (0x5770 + af, an),
                 'w %x 8000 DP%s_DP_SEC_AUD_N' % (0x57f1 + af, an), 'w %x 1 DP%s_DP_SEC_TIMESTAMP' % (0x57f5 + af, an),
                 'w %x 101 AFMT%s_AFMT_MEM_PWR' % (0x5747 + af, an), 'w %x 4000800 AFMT%s_AFMT_AUDIO_PACKET_CONTROL' % (0x5742 + af, an),
                 'w %x 300 AFMT%s_AFMT_AUDIO_PACKET_CONTROL2' % (0x5735 + af, an), 'w %x 80 AFMT%s_AFMT_INFOFRAME_CONTROL0' % (0x5743 + af, an),
                 'w %x 0 AFMT%s_AFMT_60958_0' % (0x5738 + af, an), 'w %x 10 DP%s_DP_SEC_CNTL' % (0x57eb + af, an),
                 'w %x 1110 DP%s_DP_SEC_CNTL' % (0x57eb + af, an), 'w %x 1111 DP%s_DP_SEC_CNTL' % (0x57eb + af, an),
                 'w %x 1 AFMT%s_AFMT_MEM_PWR' % (0x5747 + af, an), 'w %x 4000801 AFMT%s_AFMT_AUDIO_PACKET_CONTROL' % (0x5742 + af, an)]
            open(os.path.join(outdir, 'dp_audio.txt'), 'w').write('\n'.join(a + ep[0]) + '\n')
            open(os.path.join(outdir, 'dp_audio_on.txt'), 'w').write('\n'.join(b + ep[1]) + '\n')
    else:
        _, scdc = hdmi20_caps(edid)
        scdc_path = os.path.join(outdir, 'scdc.txt')
        if pclk > 340000:
            open(scdc_path, 'w').write('3\n')
        elif scdc:
            open(scdc_path, 'w').write('0\n')
        elif os.path.exists(scdc_path):
            os.remove(scdc_path)
    open(os.path.join(outdir, 'pclk_mhz.txt'), 'w').write('%d\n' % math.ceil(pclk / 1000))
    ep = audio_endpoint(edid) if len(edid) >= 256 else None
    if ep:
        with open(os.path.join(outdir, 'audio.txt'), 'a') as f: f.write('\n' + '\n'.join(ep[0]) + '\n')
        open(os.path.join(outdir, 'audio_on.txt'), 'w').write('\n'.join(ep[1]) + '\n')
    open(os.path.join(outdir, 'mode.txt'), 'w').write('%d %d %d %d %d %d %d %d %d %d\n' % (ha, va, pclk, ht, m['hss'], m['hse'], vt, m['vss'], m['vse'],
                                                                                         m['hpos'] | m['vpos'] << 1))
    return captured, pitch

if __name__ == '__main__':
    e = open(sys.argv[1], 'rb').read()
    want = None; dp = None; pipe = 1; dp_port = None; maxclk_override = None
    if '--pipe' in sys.argv:               # --pipe 2 / 3: DisplayPort on display pipe 2 or 3
        i = sys.argv.index('--pipe'); pipe = int(sys.argv[i + 1]); del sys.argv[i:i + 2]
    if '--dp-port' in sys.argv:
        i = sys.argv.index('--dp-port'); dp_port = int(sys.argv[i + 1]); del sys.argv[i:i + 2]
    if dp_port is None: dp_port = 3 if pipe == 3 else 2
    if '--dp' in sys.argv:                 # --dp <lanes> <rate code>: the trained link; it bounds the pixel clock (8 bpc RGB)
        i = sys.argv.index('--dp'); dp = (int(sys.argv[i + 1]), int(sys.argv[i + 2], 0)); del sys.argv[i:i + 3]
        MAXCLK = min(int(dp[0] * dp[1] * 9000 * 0.99), 595000)      # <= 595 MHz so DP_DTO phase stays under 598.874 MHz DPREFCLK
    if '--maxclk' in sys.argv:
        i = sys.argv.index('--maxclk'); maxclk_override = int(sys.argv[i + 1]); del sys.argv[i:i + 2]
    if not dp:
        if maxclk_override is not None:
            MAXCLK = maxclk_override
        else:
            max_tmds, scdc = hdmi20_caps(e)
            MAXCLK = min(600000, max_tmds) if (scdc and max_tmds > 340000) else 340000
    if len(sys.argv) > 3 and 'x' in sys.argv[3]:
        size, _, r = sys.argv[3].partition('@')
        w, h = size.split('x'); want = (int(w), int(h), float(r) if r else None)
    m = pick(e, want)
    os.makedirs(sys.argv[2], exist_ok=True)
    cap, pitch = gen(m, sys.argv[2], e, dp, pipe, dp_port)
    print('mode %dx%d@%.2f pclk %d kHz totals %dx%d pitch %d (%s)' % (m['ha'], m['va'], m['pclk'] * 1000 / (m['ht'] * m['vt']), m['pclk'], m['ht'], m['vt'],
          pitch, 'captured values' if cap else 'generated, firmware-style requests'))
