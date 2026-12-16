#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Adapter of linht-m17 for the M17 conformance harness
(https://github.com/M17-Project/m17-conformance): one JSON request on stdin,
one JSON response on stdout. See README.md.

The receiver gets I/Q at 125 kS/s, as from the SX1255: baseband vectors are
resampled and frequency modulated here, symbol vectors go through
linht-m17's own transmitter. The transmitter's I/Q is demodulated with the
phase difference of neighbouring samples.
"""
import ctypes as C
import json
import os
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.realpath(__file__))
RATE = 125000


class Rx(C.Structure):
    _fields_ = [("lsf_n", C.c_int), ("lsf", C.c_uint8 * 30), ("late_at", C.c_long), ("frames", C.c_int), ("muted", C.c_int),
                ("fn", C.c_uint16 * 256), ("pld", (C.c_uint8 * 16) * 256), ("good", C.c_uint8 * 256),
                ("eos", C.c_int), ("sms_n", C.c_int), ("sms", C.c_char * 1024), ("pkt_len", C.c_int),
                ("pkt", C.c_uint8 * (33 * 25 + 1))]


class Unsupported(Exception):
    pass


def lib():
    so = C.CDLL(os.environ.get("LINHT_M17_SO", os.path.join(HERE, "build", "linht-m17-test.so")))
    if so.lt_rx_size() != C.sizeof(Rx):
        raise RuntimeError("struct lt_rx differs from shim.c")
    return so


def bits(b, n=None):
    return {"hex": bytes(b).hex(), "bits": 8 * len(b) if n is None else n}


def raw(v):
    return bytes.fromhex(v["hex"])


def ptr(a, t):
    return a.ctypes.data_as(C.POINTER(t))


def encode(so, inp):
    """symbols of a whole transmission from linht-m17's transmitter"""
    sym = np.zeros(192 * 300, np.float32)
    if inp["mode"] == "stream":
        p = b"".join(raw(x) for x in inp["payloads"])
        n = so.lt_stream(raw(inp["lsf"]), p, len(p) // 16, ptr(sym, C.c_float))
    elif inp["mode"] == "packet":
        d = raw(inp["data"])
        if d[0] != 0x05 or d[-1] != 0 or 0 in d[1:-1]:
            raise Unsupported("linht-m17 sends only SMS packets")
        n = so.lt_sms(raw(inp["lsf"]), d[1:-1], ptr(sym, C.c_float))
    else:
        raise Unsupported("linht-m17 has no " + inp["mode"] + " mode")
    if n < 0:
        raise RuntimeError("transmitter")
    return sym[:n]


def modulate(so, sym):
    """symbols to I/Q with linht-m17's transmitter, 8 symbols flush its filter"""
    s = np.concatenate([sym, np.zeros(8)]).astype(np.float32)
    iq = np.zeros(2 * (len(s) * 27 + 1), np.int32)
    n = so.lt_iq(ptr(s, C.c_float), len(s), ptr(iq, C.c_int32))
    return iq[:2 * n]


def fm(hz):
    """deviation in Hz at 125 kS/s to I/Q at half scale"""
    ph = 2 * np.pi * np.cumsum(hz) / RATE
    x = 0.5 * np.exp(1j * ph)
    iq = np.empty(2 * len(x), np.int32)
    iq[0::2] = np.round(x.real * 2147483647)
    iq[1::2] = np.round(x.imag * 2147483647)
    return iq


def receive(so, iq):
    # the radio hears something before and after: weak noise, 80 ms
    rng = np.random.default_rng(1)
    noise = lambda: np.round(rng.normal(0, 1e-4, 2 * RATE * 80 // 1000) * 2147483647).astype(np.int32)
    iq = np.concatenate([noise(), iq, noise()])
    r = Rx()
    if so.lt_rx_run(ptr(iq, C.c_int32), len(iq) // 2, C.byref(r)):
        raise RuntimeError("receiver")
    out = {"lsf_crc_ok": r.lsf_n > 0, "fns": [], "payloads": []}
    if r.lsf_n:
        out["lsf"] = bits(r.lsf)
        if r.late_at >= 0: # 80 ms of noise, then frames of 40 ms, filter delay and syncword 185
            out["lsf_complete_frame"] = round((r.late_at - 3840 - 185) / 1920)
    for i in range(r.frames):
        if r.good[i]: # the others are muted
            out["fns"].append(r.fn[i])
            out["payloads"].append(bits(r.pld[i]))
    if r.frames:
        out["eos"] = bool(r.eos)
    out["packet_complete"] = r.sms_n > 0
    out["packet_crc_ok"] = r.sms_n > 0
    if r.sms_n:
        out["packet_data"] = bits(b"\x05" + r.sms + b"\x00")
    return out, r


def decode(so, req, iq):
    exp_bert = "bert" in req["id"]
    if exp_bert:
        raise Unsupported("linht-m17 has no BERT mode")
    out, r = receive(so, iq)
    if not r.sms_n and r.pkt_len > 2 and r.pkt[0] != 0x05:
        raise Unsupported("linht-m17 takes only SMS packets")
    return out


def run(req):
    so, op, inp = lib(), req["op"], req["inputs"]
    if op == "tx_encode":
        return {"symbols": [int(x) for x in encode(so, inp)]}
    if op == "tx_decode":
        return decode(so, req, modulate(so, np.array(inp["symbols"], np.float32)))
    if op == "baseband_decode":
        from scipy.signal import resample_poly
        x = np.fromfile(inp["samples_file"], "<f4").astype(float)
        return decode(so, req, fm(resample_poly(x, RATE // 1000, inp["sample_rate"] // 1000)))
    if op == "baseband_encode":
        iq = modulate(so, encode(so, inp)).astype(float)
        z = iq[0::2] + 1j * iq[1::2]
        hz = np.angle(z[1:] * np.conj(z[:-1])) * RATE / (2 * np.pi)
        hz.astype("<f4").tofile(inp["output_file"])
        return {"sample_rate": RATE, "unit": "hz"}
    raise Unsupported("libm17's part, see the harness's libm17 adapter")


def main():
    if "-info" in sys.argv[1:]:
        v = subprocess.run(["git", "-C", HERE, "describe", "--always", "--dirty"],
                           capture_output=True, text=True).stdout.strip()
        print(json.dumps({"implementation": "github.com/M17-Project/LinHT-utils/linht-m17",
                          "version": v or "unknown"}))
        return
    try:
        r = {"outputs": run(json.load(sys.stdin))}
    except Unsupported as e:
        r = {"unsupported": str(e)}
    except Exception as e:
        r = {"error": "%s: %s" % (type(e).__name__, e)}
    print(json.dumps(r))


main()
