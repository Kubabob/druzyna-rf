#!/usr/bin/env python3
import argparse
import base64
import csv
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import Iterator, List

import numpy as np

# Matches csi_frame.h (36 bytes total, little-endian)
HDR_FORMAT = "<HBBIQ6s6sbbBBBBH"
HDR_SIZE = struct.calcsize(HDR_FORMAT)
CSI_FRAME_MAGIC = 0xC5A1
CSI_FRAME_VERSION = 1
CSI_MAX_IQ_LEN = 384
CSI_FLAG_FIRST_WORD_INVALID = 0x01
CSI_LINE_PREFIX = "#C:"

assert HDR_SIZE == 36, f"Expected 36-byte header, got {HDR_SIZE}"


@dataclass
class CsiFrame:
    version: int
    flags: int
    seq: int
    ts_us: int
    rx_mac: str
    tx_mac: str
    rssi: int
    noise_floor: int
    channel: int
    sig_mode: int
    mcs: int
    cwb: int
    iq_len: int
    i: np.ndarray
    q: np.ndarray
    amplitude: np.ndarray
    phase_rad: np.ndarray

    @property
    def first_word_invalid(self) -> bool:
        return bool(self.flags & CSI_FLAG_FIRST_WORD_INVALID)

    @property
    def num_subcarriers(self) -> int:
        return len(self.amplitude)


def _format_mac(raw: bytes) -> str:
    return ":".join(f"{b:02x}" for b in raw)


def decode_frame_bytes(raw: bytes) -> CsiFrame:
    if len(raw) < HDR_SIZE:
        raise ValueError(f"Frame too short ({len(raw)} bytes < {HDR_SIZE})")

    (
        magic,
        version,
        flags,
        seq,
        ts_us,
        rx_mac_b,
        tx_mac_b,
        rssi,
        noise_floor,
        channel,
        sig_mode,
        mcs,
        cwb,
        iq_len,
    ) = struct.unpack(HDR_FORMAT, raw[:HDR_SIZE])

    if magic != CSI_FRAME_MAGIC:
        raise ValueError(f"Bad magic: 0x{magic:04x} (expected 0x{CSI_FRAME_MAGIC:04x})")
    if version != CSI_FRAME_VERSION:
        raise ValueError(f"Unsupported version: {version}")
    if iq_len > CSI_MAX_IQ_LEN:
        raise ValueError(f"iq_len {iq_len} exceeds CSI_MAX_IQ_LEN ({CSI_MAX_IQ_LEN})")
    if len(raw) < HDR_SIZE + iq_len:
        raise ValueError(
            f"Truncated IQ payload: have {len(raw) - HDR_SIZE}, expected {iq_len}"
        )

    iq_bytes = raw[HDR_SIZE : HDR_SIZE + iq_len]
    even_len = (iq_len // 2) * 2
    iq = np.frombuffer(iq_bytes[:even_len], dtype=np.int8).astype(np.float32)

    i_vals = iq[0::2]
    q_vals = iq[1::2]
    amp = np.hypot(i_vals, q_vals)
    phase = np.arctan2(q_vals, i_vals)

    return CsiFrame(
        version=version,
        flags=flags,
        seq=seq,
        ts_us=ts_us,
        rx_mac=_format_mac(rx_mac_b),
        tx_mac=_format_mac(tx_mac_b),
        rssi=rssi,
        noise_floor=noise_floor,
        channel=channel,
        sig_mode=sig_mode,
        mcs=mcs,
        cwb=cwb,
        iq_len=iq_len,
        i=i_vals,
        q=q_vals,
        amplitude=amp,
        phase_rad=phase,
    )


def iter_csilog(path: Path) -> Iterator[CsiFrame]:
    raw_bytes = path.read_bytes()

    if b"#C:" in raw_bytes:
        for line_no, line in enumerate(raw_bytes.splitlines(), start=1):
            idx = line.find(CSI_LINE_PREFIX.encode("ascii"))
            if idx == -1:
                continue
            b64_part = line[idx + len(CSI_LINE_PREFIX) :].strip()
            if not b64_part:
                continue
            try:
                decoded = base64.b64decode(b64_part)
                yield decode_frame_bytes(decoded)
            except Exception as exc:
                print(f"[warn] line {line_no}: skipped ({exc})")
        return

    offset = 0
    total = len(raw_bytes)
    while offset + HDR_SIZE <= total:
        magic, version = struct.unpack_from("<HB", raw_bytes, offset)
        if magic != CSI_FRAME_MAGIC or version != CSI_FRAME_VERSION:
            offset += 1
            continue
        iq_len = struct.unpack_from("<H", raw_bytes, offset + 34)[0]
        if iq_len > CSI_MAX_IQ_LEN:
            offset += 1
            continue
        frame_end = offset + HDR_SIZE + iq_len
        if frame_end > total:
            break
        try:
            yield decode_frame_bytes(raw_bytes[offset:frame_end])
        except Exception as exc:
            print(f"[warn] offset {offset}: skipped ({exc})")
            offset += 1
            continue
        offset = frame_end


def export_subcarrier_csv(
    frames: List[CsiFrame], out_csv: Path, include_deg: bool = False
) -> None:
    if not frames:
        print("No valid CSI frames to export.")
        return

    max_sc = max(f.num_subcarriers for f in frames)
    sc_cols: List[str] = []
    for k in range(max_sc):
        sc_cols.extend([f"i_{k}", f"q_{k}", f"amp_{k}", f"phase_rad_{k}"])
        if include_deg:
            sc_cols.append(f"phase_deg_{k}")

    base_header = [
        "seq",
        "ts_us",
        "rx_mac",
        "tx_mac",
        "rssi",
        "noise_floor",
        "channel",
        "sig_mode",
        "mcs",
        "cwb",
        "first_word_invalid",
        "num_subcarriers",
    ]

    with out_csv.open("w", newline="") as fp:
        writer = csv.writer(fp)
        writer.writerow(base_header + sc_cols)

        for f in frames:
            row = [
                f.seq,
                f.ts_us,
                f.rx_mac,
                f.tx_mac,
                f.rssi,
                f.noise_floor,
                f.channel,
                f.sig_mode,
                f.mcs,
                f.cwb,
                int(f.first_word_invalid),
                f.num_subcarriers,
            ]
            phase_deg = np.degrees(f.phase_rad) if include_deg else None
            for k in range(max_sc):
                if k < f.num_subcarriers:
                    row.extend(
                        [
                            f"{f.i[k]:.0f}",
                            f"{f.q[k]:.0f}",
                            f"{f.amplitude[k]:.4f}",
                            f"{f.phase_rad[k]:.6f}",
                        ]
                    )
                    if include_deg and phase_deg is not None:
                        row.append(f"{phase_deg[k]:.3f}")
                else:
                    row.extend([""] * (5 if include_deg else 4))
            writer.writerow(row)

    print(f"Wrote {len(frames)} frames x {max_sc} subcarriers to {out_csv}")


def main() -> None:
    parser = argparse.ArgumentParser(
        description="Decode .csilog files and export subcarrier I/Q, amplitude, and phase"
    )
    parser.add_argument("csilog", type=Path, help="Path to .csilog file")
    parser.add_argument(
        "-o",
        "--out",
        "--csv",
        dest="out_csv",
        type=Path,
        default=None,
        help="Output CSV file path for subcarrier I/Q, amplitude, and phase",
    )
    parser.add_argument(
        "--phase-deg",
        action="store_true",
        help="Also include phase_deg_<k> columns alongside phase_rad_<k>",
    )
    parser.add_argument(
        "--skip-first-word-invalid",
        action="store_true",
        help="Ignore frames where CSI_FLAG_FIRST_WORD_INVALID is set",
    )
    args = parser.parse_args()

    frames = [
        f
        for f in iter_csilog(args.csilog)
        if not (args.skip_first_word_invalid and f.first_word_invalid)
    ]

    print(f"Decoded {len(frames)} valid CSI frames from {args.csilog}")
    if not frames:
        return

    if args.out_csv:
        export_subcarrier_csv(frames, args.out_csv, include_deg=args.phase_deg)
    else:
        print("Tip: pass --out csi_raw_amp_phase.csv to write subcarrier data to a file.")


if __name__ == "__main__":
    main()