"""Verify the measured export protocol. No clip access or rendering on the hub."""
import contextlib
import ctypes
import hashlib
import io
import math
import os
import re
import stat
import struct
from pathlib import Path
from statistics import median

CLIP_HASH = '4815051e7e95d8ed861bf0c71b51ee88d052d63ed49afceedebdf14f993ed267'


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def reject_reparse_ancestors(path, label='path'):
    """Ensure path and all existing ancestors are real directories/files, not symlinks or junctions."""
    abs_path = Path(os.path.abspath(path))
    for ancestor in reversed((abs_path, *abs_path.parents)):
        if ancestor == ancestor.parent:
            continue
        if ancestor.exists() or ancestor.is_symlink():
            if ancestor.is_symlink() or (getattr(ancestor.lstat(), 'st_file_attributes', 0) & 0x400):
                raise ValueError(f'reparse point under {label}: {ancestor}')
    return abs_path


def _nt_preopen_expected_path(abs_p):
    """Expand 8.3 short names before os.open without following reparse points."""
    raw = str(abs_p)
    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    buf_len = 32768
    buf = ctypes.create_unicode_buffer(buf_len)
    kernel32.GetLongPathNameW.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint32]
    kernel32.GetLongPathNameW.restype = ctypes.c_uint32
    n = kernel32.GetLongPathNameW(raw, buf, buf_len)
    if 0 < n < buf_len:
        return os.path.normcase(buf.value)
    return os.path.normcase(os.path.abspath(raw))


def _verify_nt_handle_path(fd, abs_p, label, expected=None):
    """Fail closed if the opened Windows handle resolved outside abs_p (e.g. parent junction race)."""
    import msvcrt
    handle = msvcrt.get_osfhandle(fd)
    buf_len = 32768
    buf = ctypes.create_unicode_buffer(buf_len)
    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel32.GetFinalPathNameByHandleW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32]
    kernel32.GetFinalPathNameByHandleW.restype = ctypes.c_uint32
    n = kernel32.GetFinalPathNameByHandleW(handle, buf, buf_len, 0)
    if n == 0 or n >= buf_len:
        raise ValueError(f'unverified handle path under {label}: {abs_p}')
    final = buf.value
    if final.startswith('\\\\?\\UNC\\'):
        final = '\\\\' + final[8:]
    elif final.startswith('\\\\?\\'):
        final = final[4:]
    exp = expected if expected is not None else _nt_preopen_expected_path(abs_p)
    if os.path.normcase(final) != exp:
        raise ValueError(f'reparse point race under {label}: {abs_p} -> {final}')


def open_dir_chain_posix(dir_path, opened=None, fds=None, immutable=False):
    """Open dir_path component-by-component from its root anchor using dir_fd + O_NOFOLLOW."""
    if opened is None:
        opened = {}
    if fds is None:
        fds = []
    dir_flags = (
        os.O_RDONLY
        | getattr(os, 'O_NOFOLLOW', 0)
        | getattr(os, 'O_DIRECTORY', 0)
        | getattr(os, 'O_CLOEXEC', 0)
    )
    def _snap(st):
        if immutable:
            return (st.st_dev, st.st_ino, st.st_mtime_ns, st.st_ctime_ns)
        return (st.st_dev, st.st_ino)
    newly_opened = 0
    try:
        path_cls = type(dir_path)
        anchor_str = dir_path.anchor or '/'
        anchor = path_cls(anchor_str)
        parts = dir_path.parts[1:] if dir_path.anchor else dir_path.parts
        if anchor not in opened:
            afd = os.open(str(anchor), dir_flags)
            try:
                asnap = _snap(os.fstat(afd))
            except Exception:
                try:
                    os.close(afd)
                except OSError:
                    pass
                raise
            opened[anchor] = afd
            fds.append((anchor, afd, asnap))
            newly_opened += 1
        cur = anchor
        cur_fd = opened[anchor]
        for part in parts:
            cur = cur / part
            if cur not in opened:
                cfd = os.open(part, dir_flags, dir_fd=cur_fd)
                try:
                    csnap = _snap(os.fstat(cfd))
                except Exception:
                    try:
                        os.close(cfd)
                    except OSError:
                        pass
                    raise
                opened[cur] = cfd
                fds.append((cur, cfd, csnap))
                newly_opened += 1
            cur_fd = opened[cur]
        return cur_fd, fds
    except Exception:
        for _ in range(newly_opened):
            p_rem, dfd, _ = fds.pop()
            opened.pop(p_rem, None)
            try:
                os.close(dfd)
            except OSError:
                pass
        raise


DEFAULT_MAX_NO_REPARSE_BYTES = 256 * 1024 * 1024


def read_no_reparse(path, label='path', max_bytes=DEFAULT_MAX_NO_REPARSE_BYTES):
    """Read file bytes without following symlinks or junctions, verifying handle identity after open."""
    if max_bytes is None:
        max_bytes = DEFAULT_MAX_NO_REPARSE_BYTES
    p = Path(path)
    abs_p = reject_reparse_ancestors(p, label=label)
    preopen_expected = _nt_preopen_expected_path(abs_p) if os.name == 'nt' else None
    flags = os.O_RDONLY | getattr(os, 'O_BINARY', 0) | getattr(os, 'O_NOFOLLOW', 0) | getattr(os, 'O_CLOEXEC', 0)
    dir_fds = []
    fd = None
    try:
        if os.name != 'nt':
            parent_fd, dir_fds = open_dir_chain_posix(abs_p.parent)
            fd = os.open(abs_p.name, flags | getattr(os, 'O_NONBLOCK', 0), dir_fd=parent_fd)
        else:
            fd = os.open(abs_p, flags)
            _verify_nt_handle_path(fd, abs_p, label, expected=preopen_expected)
        st_fd = os.fstat(fd)
        if not stat.S_ISREG(st_fd.st_mode):
            raise ValueError(f'non-regular file under {label}: {abs_p}')
        st_lstat = os.lstat(abs_p)
        if (getattr(st_lstat, 'st_file_attributes', 0) or 0) & 0x400:
            raise ValueError(f'reparse point under {label}: {abs_p}')
        if (st_fd.st_dev, st_fd.st_ino) != (st_lstat.st_dev, st_lstat.st_ino):
            raise ValueError(f'reparse point race under {label}: {abs_p}')
        if max_bytes is not None and st_fd.st_size > max_bytes:
            raise ValueError(f'oversized {label}: {abs_p}')
        reject_reparse_ancestors(abs_p, label=label)
        with os.fdopen(fd, 'rb', closefd=False) as f:
            data = f.read(max_bytes + 1) if max_bytes is not None else f.read()
        if max_bytes is not None and len(data) > max_bytes:
            raise ValueError(f'oversized {label}: {abs_p}')
        for dir_path, dfd, dsnap in dir_fds:
            st_dfd = os.fstat(dfd)
            st_dpath = os.lstat(str(dir_path))
            if (st_dfd.st_dev, st_dfd.st_ino) != dsnap or (st_dpath.st_dev, st_dpath.st_ino) != dsnap:
                raise ValueError(f'reparse point race under {label}: {dir_path}')
        return data
    finally:
        if fd is not None:
            os.close(fd)
        for _, dfd, _ in reversed(dir_fds):
            os.close(dfd)


def digest(path):
    return hashlib.sha256(read_no_reparse(path, label='digest')).hexdigest()


def saved_curve_check(data, candidate, reference):
    """A changed final keyframe must invalidate resume, including interior frames."""
    require(len(data) == len(candidate) == len(reference) >= 3, 'resume frame count')
    require(candidate == reference, 'resume differs from clean re-export')
    require(data[0] == reference[0] and all(a != b for a, b in zip(data[1:], reference[1:])),
            'keyframe change not reflected')


def _read_u32_array(buf, kind, n, offset):
    require(kind in (3, 4) and n >= 1, 'DNG strip tag layout')
    width = 2 if kind == 3 else 4
    fmt = '<H' if kind == 3 else '<I'
    if width * n <= 4:
        raw = struct.pack('<I', offset)
        return [struct.unpack_from(fmt, raw, j * width)[0] for j in range(n)]
    require(offset + width * n <= len(buf), 'truncated DNG strip table')
    return [struct.unpack_from(fmt, buf, offset + j * width)[0] for j in range(n)]


def read_tags(path, expected_compression=None, expected_width=None, expected_height=None, expected_bps=None):
    """Read the numeric IFD entries directly from a little-endian CinemaDNG."""
    is_bytes = isinstance(path, (bytes, bytearray, memoryview))
    ctx = contextlib.nullcontext(io.BytesIO(path)) if is_bytes else path.open('rb')
    with ctx as f:
        buf = f.read(65536)
        file_size = len(path) if is_bytes else os.fstat(f.fileno()).st_size
        require(len(buf) >= 8 and buf[:4] == b'II*\x00', 'DNG byte order or header')
        table, = struct.unpack_from('<I', buf, 4)
        require(8 <= table and table + 2 <= len(buf), 'truncated DNG IFD')
        count, = struct.unpack_from('<H', buf, table)
        ifd_end = table + 2 + 12 * count + 4
        require(ifd_end <= len(buf), 'truncated DNG IFD')
        # Match dng.c's IFD types even when all the signed numerators are positive.
        layout = {50730: (10, 1), 50728: (5, 3), 50718: (5, 2)}
        tags = {}
        strip_offsets = None
        strip_counts = None
        img_width = None
        img_height = None
        img_bps = None
        img_comp = None
        meta_ranges = []
        for i in range(count):
            tag, kind, n, offset = struct.unpack_from('<HHII', buf, table + 2 + 12 * i)
            if tag == 256:
                require(img_width is None, 'duplicate DNG image width')
                require(n == 1 and kind in (3, 4), 'incomplete DNG image geometry')
                img_width = offset & 0xFFFF if kind == 3 else offset
            elif tag == 257:
                require(img_height is None, 'duplicate DNG image height')
                require(n == 1 and kind in (3, 4), 'incomplete DNG image geometry')
                img_height = offset & 0xFFFF if kind == 3 else offset
            elif tag == 258:
                require(img_bps is None, 'duplicate DNG bit depth')
                require(n == 1 and kind in (3, 4), 'incomplete DNG image geometry')
                img_bps = offset & 0xFFFF if kind == 3 else offset
            elif tag == 259:
                require(img_comp is None, 'duplicate DNG compression')
                require(n == 1 and kind in (3, 4), 'incomplete DNG image geometry')
                img_comp = offset & 0xFFFF if kind == 3 else offset
            elif tag == 273:
                require(strip_offsets is None, 'duplicate DNG strip offsets')
                strip_offsets = _read_u32_array(buf, kind, n, offset)
                if n * 4 > 4:
                    meta_ranges.append((offset, offset + n * 4))
            elif tag == 279:
                require(strip_counts is None, 'duplicate DNG strip counts')
                strip_counts = _read_u32_array(buf, kind, n, offset)
                if n * 4 > 4:
                    meta_ranges.append((offset, offset + n * 4))
            elif tag in layout:
                require(tag not in tags and (kind, n) == layout[tag], 'DNG tag layout')
                require(offset + 8 * n <= len(buf), 'truncated DNG rationals')
                meta_ranges.append((offset, offset + 8 * n))
                fmt = '<ii' if kind == 10 else '<II'
                pairs = [struct.unpack_from(fmt, buf, offset + 8 * j) for j in range(n)]
                require(all(b != 0 for _, b in pairs), 'zero DNG denominator')
                tags[tag] = tuple(a / b for a, b in pairs)
        require(len(tags) == 3, 'missing DNG exposure, white balance or geometry')
        require(strip_offsets and strip_counts and len(strip_offsets) == len(strip_counts),
                'missing DNG image strips')
        meta_ranges.append((table, ifd_end))
        for off, cnt in zip(strip_offsets, strip_counts):
            require(cnt > 0 and off >= 8 and off + cnt <= file_size
                    and all(not (off < m_end and off + cnt > m_start) for m_start, m_end in meta_ranges),
                    'truncated DNG image strip')
        any_img_tag = any(x is not None for x in (img_width, img_height, img_bps, img_comp))
        if any_img_tag or any(x is not None for x in (expected_compression, expected_width, expected_height, expected_bps)):
            require(img_width and img_height and img_bps in (8, 16) and img_comp is not None, 'incomplete DNG image geometry')
        if expected_width is not None:
            require(img_width == expected_width, 'unexpected DNG width')
        if expected_height is not None:
            require(img_height == expected_height, 'unexpected DNG height')
        if expected_bps is not None:
            require(img_bps == expected_bps, 'unexpected DNG bit depth')
        if expected_compression is not None:
            require(img_comp == expected_compression, 'unexpected DNG compression')
        if img_comp == 1:
            intervals = sorted((off, off + cnt) for off, cnt in zip(strip_offsets, strip_counts))
            covered = 0
            cur_end = 0
            for s, e in intervals:
                if e > cur_end:
                    covered += e - max(s, cur_end)
                    cur_end = e
            require(covered >= img_width * img_height * ((img_bps + 7) // 8), 'truncated DNG image strip')
            for off, cnt in zip(strip_offsets, strip_counts):
                f.seek(off + cnt - 1)
                require(len(f.read(1)) == 1, 'truncated DNG image strip')
        elif img_comp == 7:
            for off, cnt in zip(strip_offsets, strip_counts):
                require(cnt >= 4, 'invalid lossless JPEG DNG strip')
                f.seek(off)
                hdr = f.read(min(cnt, 4096))
                f.seek(off + cnt - 2)
                eoi = f.read(2)
                require(len(hdr) >= 4 and hdr[:2] == b'\xff\xd8' and eoi == b'\xff\xd9',
                        'invalid lossless JPEG DNG strip')
                pos = 2
                sof_dims = None
                sof_ids = None
                dht_tables = {}
                sos_tables = []
                saw_sos = False
                sos_end = None
                limit = len(hdr) - (2 if cnt <= 4096 else 0)
                while pos < limit:
                    require(hdr[pos] == 0xFF, 'invalid lossless JPEG DNG strip')
                    while pos < limit and hdr[pos] == 0xFF:
                        pos += 1
                    require(pos < limit, 'invalid lossless JPEG DNG strip')
                    marker = hdr[pos]
                    pos += 1
                    require(marker in (0xC3, 0xC4, 0xDA), 'invalid lossless JPEG DNG strip')
                    require(pos + 2 <= limit, 'invalid lossless JPEG DNG strip')
                    seg_len, = struct.unpack_from('>H', hdr, pos)
                    require(seg_len >= 2 and pos + seg_len <= limit, 'invalid lossless JPEG DNG strip')
                    if marker == 0xC4:
                        t_pos = pos + 2
                        t_end = pos + seg_len
                        require(t_pos < t_end, 'invalid lossless JPEG DNG strip')
                        while t_pos < t_end:
                            require(t_pos + 17 <= t_end, 'invalid lossless JPEG DNG strip')
                            tc_th = hdr[t_pos]
                            require((tc_th >> 4) == 0 and (tc_th & 0x0F) <= 3, 'invalid lossless JPEG DNG strip')
                            counts = hdr[t_pos + 1:t_pos + 17]
                            num_syms = sum(counts)
                            require(num_syms > 0, 'invalid lossless JPEG DNG strip')
                            kraft = sum(c << (15 - idx) for idx, c in enumerate(counts))
                            require(kraft < 65536, 'invalid lossless JPEG DNG strip')
                            t_pos += 17
                            require(t_pos + num_syms <= t_end, 'invalid lossless JPEG DNG strip')
                            syms = hdr[t_pos:t_pos + num_syms]
                            require(all(s <= 16 for s in syms) and len(set(syms)) == num_syms,
                                    'invalid lossless JPEG DNG strip')
                            t_pos += num_syms
                            codes_by_len = [{} for _ in range(17)]
                            fast_lut = [None] * 256
                            code = 0
                            sym_idx = 0
                            for bit_len in range(1, 17):
                                for _ in range(counts[bit_len - 1]):
                                    sym = syms[sym_idx]
                                    sym_idx += 1
                                    codes_by_len[bit_len][code] = sym
                                    if bit_len <= 8:
                                        shift = 8 - bit_len
                                        base_b = code << shift
                                        for suffix in range(1 << shift):
                                            fast_lut[base_b | suffix] = (bit_len, sym)
                                    code += 1
                                code <<= 1
                            dht_tables[tc_th & 0x0F] = (fast_lut, codes_by_len)
                    elif marker == 0xC3:
                        require(sof_ids is None and seg_len >= 8, 'invalid lossless JPEG DNG strip')
                        precision = hdr[pos + 2]
                        sof_h, sof_w = struct.unpack_from('>HH', hdr, pos + 3)
                        comps = hdr[pos + 7]
                        require(seg_len == 8 + 3 * comps, 'invalid lossless JPEG DNG strip')
                        require(2 <= precision <= 16 and (img_bps is None or precision <= img_bps)
                                and (img_bps != 8 or precision == 8),
                                'invalid lossless JPEG DNG strip')
                        require(sof_w > 0 and sof_h > 0 and comps == 1
                                and ((sof_w == img_width and sof_h == img_height)
                                     or (img_height % 2 == 0 and sof_w == 2 * img_width and 2 * sof_h == img_height)),
                                'invalid lossless JPEG DNG strip')
                        sof_dims = (sof_w, sof_h)
                        sof_ids = []
                        for j in range(comps):
                            cid, hv, tq = hdr[pos + 8 + 3 * j:pos + 11 + 3 * j]
                            require(hv == 0x11 and tq == 0, 'invalid lossless JPEG DNG strip')
                            sof_ids.append(cid)
                        require(len(set(sof_ids)) == comps, 'invalid lossless JPEG DNG strip')
                    elif marker == 0xDA:
                        require(sof_ids is not None and dht_tables and seg_len >= 6,
                                'invalid lossless JPEG DNG strip')
                        ns = hdr[pos + 2]
                        require(ns == len(sof_ids) and seg_len == 6 + 2 * ns, 'invalid lossless JPEG DNG strip')
                        sos_ids = [hdr[pos + 3 + 2 * j] for j in range(ns)]
                        require(len(set(sos_ids)) == ns and set(sos_ids) == set(sof_ids),
                                'invalid lossless JPEG DNG strip')
                        sos_tables = []
                        for j in range(ns):
                            td_ta = hdr[pos + 4 + 2 * j]
                            require((td_ta & 0x0F) == 0, 'invalid lossless JPEG DNG strip')
                            th = td_ta >> 4
                            require(th in dht_tables, 'invalid lossless JPEG DNG strip')
                            tbl = dht_tables[th]
                            require(all(s <= precision for d in tbl[1] for s in d.values()),
                                    'invalid lossless JPEG DNG strip')
                            sos_tables.append(tbl)
                        ss = hdr[pos + 3 + 2 * ns]
                        se = hdr[pos + 4 + 2 * ns]
                        ah_al = hdr[pos + 5 + 2 * ns]
                        require(1 <= ss <= 7 and se == 0 and (ah_al >> 4) == 0 and (ah_al & 0x0F) < precision,
                                'invalid lossless JPEG DNG strip')
                        saw_sos = True
                        sos_end = pos + seg_len
                        break
                    pos += seg_len
                require(sof_ids is not None and sof_dims is not None and saw_sos and sos_end is not None and sos_end < cnt - 2,
                        'invalid lossless JPEG DNG strip')
                f.seek(off + sos_end)
                entropy = f.read((cnt - 2) - sos_end)
                require(len(entropy) == (cnt - 2) - sos_end, 'invalid lossless JPEG DNG strip')
                if b'\xff' in entropy:
                    raw = bytearray()
                    e_idx = 0
                    while True:
                        ff_pos = entropy.find(b'\xff', e_idx)
                        if ff_pos < 0:
                            raw.extend(entropy[e_idx:])
                            break
                        raw.extend(entropy[e_idx:ff_pos])
                        require(ff_pos + 1 < len(entropy), 'invalid lossless JPEG DNG strip')
                        nxt = entropy[ff_pos + 1]
                        require(nxt == 0x00, 'invalid lossless JPEG DNG strip')
                        raw.append(0xFF)
                        e_idx = ff_pos + 2
                    bit_bytes = bytes(raw)
                else:
                    bit_bytes = entropy
                b_len = len(bit_bytes)
                b_pos = 0
                acc = 0
                nbits = 0
                total_pixels = sof_dims[0] * sof_dims[1]
                for _ in range(total_pixels):
                    for fast_lut, codes_by_len in sos_tables:
                        while nbits < 16 and b_pos < b_len:
                            acc = (acc << 8) | bit_bytes[b_pos]
                            b_pos += 1
                            nbits += 8
                        require(nbits >= 1, 'invalid lossless JPEG DNG strip')
                        if nbits >= 8:
                            hit = fast_lut[(acc >> (nbits - 8)) & 0xFF]
                        else:
                            hit = None
                        if hit is not None:
                            code_bits, ssss = hit
                            nbits -= code_bits
                            acc &= (1 << nbits) - 1
                        else:
                            code_val = 0
                            ssss = -1
                            max_try = min(16, nbits)
                            for blen in range(1, max_try + 1):
                                code_val = (code_val << 1) | ((acc >> (nbits - blen)) & 1)
                                sym = codes_by_len[blen].get(code_val)
                                if sym is not None:
                                    ssss = sym
                                    nbits -= blen
                                    acc &= (1 << nbits) - 1
                                    break
                            require(ssss >= 0, 'invalid lossless JPEG DNG strip')
                        if ssss and ssss != 16:
                            while nbits < ssss and b_pos < b_len:
                                acc = (acc << 8) | bit_bytes[b_pos]
                                b_pos += 1
                                nbits += 8
                            require(nbits >= ssss, 'invalid lossless JPEG DNG strip')
                            nbits -= ssss
                            acc &= (1 << nbits) - 1
                require(b_pos == b_len and 0 <= nbits < 8, 'invalid lossless JPEG DNG strip')
                if nbits:
                    pad = acc & ((1 << nbits) - 1)
                    # liblj92 (src/mlv/liblj92/lj92.c:2009-2015) zero-pads the final partial byte; ITU-T T.81 uses 1-bits.
                    require(pad == 0 or pad == (1 << nbits) - 1, 'invalid lossless JPEG DNG strip')
    return tags


def read_tags_and_digest(path, expected_compression=None, expected_width=None, expected_height=None, expected_bps=None):
    """Read tags and compute SHA-256 from one atomic no-reparse read of a DNG."""
    raw = read_no_reparse(path, label='dng', max_bytes=128 * 1024 * 1024)
    return (
        read_tags(
            raw,
            expected_compression=expected_compression,
            expected_width=expected_width,
            expected_height=expected_height,
            expected_bps=expected_bps,
        ),
        hashlib.sha256(raw).hexdigest(),
    )


def expected_neutral(kelvin, tint):
    # Measured Canon WB knots bracketing both fixtures. Green is the unit channel.
    knots = ((5011, 2081, 1760), (5517, 2197, 1641), (6018, 2291, 1542), (6509, 2365, 1476))
    for low, high in zip(knots, knots[1:]):
        if low[0] <= kelvin <= high[0]:
            span = high[0] - low[0]
            render = 10 * (tint / 100) ** 1.75

            def channel(index, divisor):
                milli = ((high[0] - kelvin) * low[index] + (kelvin - low[0]) * high[index]) / span
                return 1000000 / int(1000 * milli + 1000000 * render / divisor + .5)

            return channel(1, 19), 1., channel(2, 11)
    raise ValueError('fixture temperature')


def short_neutral(i, mode):
    # Two keyframes reduce to linear interpolation in reciprocal temperature.
    finish, tint = (5650, 5) if mode == 'saved' else (6150, 10)
    kelvin = 15 * 5200 * finish / ((15 - i) * finish + i * 5200)
    return expected_neutral(10 * int(kelvin / 10 + .5), int(i * tint / 15 + .5))


def check_tags(tags, mode):
    require(mode in ('saved', 'fresh', 'resume'), 'unknown sidecar curve')
    require(len(tags) == 16, 'tag count')
    for i, tag in enumerate(tags):
        step = 2 if mode == 'saved' else 4
        require(tuple(tag[50730]) == ((10 + step * i) / 100,), 'wrong exposure')
        require(tuple(tag[50718]) == (3., 1.), 'wrong RAWC geometry')
        require(tuple(tag[50728]) == short_neutral(i, mode), f'wrong white balance at frame {i}')
    require(len({tuple(t[50728]) for t in tags}) == 16, 'constant WB')


def single(lines, prefix):
    values = [line for line in lines if line.startswith(prefix)]
    require(len(values) == 1, 'missing or duplicate ' + prefix)
    return values[0][len(prefix):]


def verify_export(text, pins):
    """Read every line of a paired three-round trial, including the individual frame flags."""
    host = pins['host'].lower()
    require(host in ('bachelor', 'ultra-magnus'), 'unknown host')
    n = pins['frames']
    require(type(n) is int and 16 <= n <= 100000, 'frame budget')
    require(re.fullmatch('[a-f0-9]{40}', pins['source']), 'source')
    lines = text.splitlines()
    require(single(lines, 'HOST ').split()[0].lower() == host, 'wrong hardware')
    device_lines = [s for s in lines if s.startswith('DEVICE ')]
    require(len(device_lines) == 1 and re.match(r'^DEVICE NVIDIA(?!(?: +.*)?(?i:\bcompatible\b))(?: +.*)? +driver=\S+', device_lines[0]) is not None,
            'NVIDIA driver record')
    require(not re.search(r'GPU_FALLBACK|ATTRCUDA_OWNER_VIEW_LEFT|'
            r'\[BATCH\] ERROR|NO_MEASUREMENT', text), 'incomplete or failed job')
    for name in ('MLVApp.exe', 'igpu_recon_cuda.dll', 'saved.marxml'):
        actual = single(lines, 'FILE ' + name + ' ').lower()
        require(re.fullmatch('[0-9a-f]{64}', actual) and actual == pins[name].lower(), name)
    parts = pins['parts']
    require(parts and len(parts) == len([s for s in lines if s.startswith('PART ')]), 'input parts')
    for i, h in enumerate(parts):
        require(re.fullmatch('[0-9A-Fa-f]{64}', h) and
                single(lines, f'PART {i} ').lower() == h.lower(), 'input hash')
    starts = [i for i, line in enumerate(lines) if line.startswith('BEGIN ')]
    require(len(starts) == 6, 'missing trial')
    complete_lines = [i for i, line in enumerate(lines[starts[-1]:]) if line.startswith('[BATCH] COMPLETE ')]
    require(len(complete_lines) == 1
            and any(line == 'VIEWS_CLOSED' for line in lines[starts[-1] + complete_lines[0] + 1:]),
            'views not closed after trials')
    starts.append(len(lines))
    first = 'gpu' if host == 'bachelor' else 'cpu'
    second = 'cpu' if first == 'gpu' else 'gpu'
    reference = None
    runs = []
    for t, arm in enumerate([first, second, second, first, first, second], 1):
        block = lines[starts[t-1]:starts[t]]
        require(single(block, f'BEGIN {t} ').split()[0] == arm, 'order')
        gpu = arm == 'gpu'
        prefix = f'TRIAL {t} {(t+1)//2} saved {arm} '
        wall, rc, size, record = single(block, prefix).split(maxsplit=3)
        require(rc == '0' and int(size) > 0 and int(wall) > 0, 'failed trial')
        require(re.search(r' diso=1 codec=7 .* la=1 dyn=[0-9a-f]{16}$', record), 'dynamic grade')
        require(single(block, '[BATCH] LOOK_ASSIST dynamic_curve ') ==
                'source=saved keyframes=3 dynamic=true', 'ignored saved look')
        grade = single(block, '[BATCH] LOOK_ASSIST applied ')
        fp = single(block, '[BATCH] FINGERPRINT ')
        require(re.search(r'(?:^|\s)dualIso=1(?:\s|$)', fp) is not None
                and re.search(r'(?:^|\s)disoAveraging=0(?:\s|$)', fp) is not None, 'wrong reconstruction')
        gpu_lines = [s for s in block if s.startswith('[BATCH] GPU_EXPORT ')]
        expected = [f'[BATCH] GPU_EXPORT owner-clip gpuFrames={n} frames={n}'] if gpu else []
        require(gpu_lines == expected, 'GPU total')
        require(len([s for s in block if s.startswith('[BATCH] DONE ')]) == 1, 'duplicate or missing DONE')
        require(len([s for s in block if s.startswith('[BATCH] COMPLETE ')]) == 1, 'duplicate or missing COMPLETE')
        seq = float(single(block, f'[BATCH] DONE owner-clip exported={n} skipped=0 elapsed='))
        app = float(single(block, '[BATCH] COMPLETE files=1 succeeded=1 failed=0 total_elapsed='))
        elapsed = int(wall) / 1000
        require(0 < seq <= app <= elapsed + .15, 'timing')
        flags = '111' if gpu else '000'
        require(single(block, f'ROUTE {t} ').split(',') ==
                [f'{i}:{flags}' for i in range(n)], 'per-frame fallback or reordered frames')
        counts = [n, n*gpu, n*gpu, n*gpu, n*(not gpu)]
        prefix = f"PROFILE {t} {pins['source'][:9]} lossless " + ' '.join(map(str, counts)) + ' '
        stages = list(map(float, single(block, prefix).split(',')))
        require(len(stages) == 6 and all(math.isfinite(v) and 0 < v <= seq * 1000 for v in stages)
                and sum(stages[:5]) <= seq * 1000 + 1, 'stage timing')
        hashes = []
        for i in range(0, n, 8):
            group = single(block, f'HASH {t} {i} ').split(',')
            require(len(group) == min(8, n-i), 'DNG chunk')
            hashes.extend(group)
        require(len({hashes[i] for i in (0, n//2, n-1)}) == 3, 'identical anchor DNGs')
        require(len(hashes) == n and all(re.fullmatch('[0-9A-Fa-f]{64}', h) for h in hashes),
                'DNG set')
        tags = []
        for i, ev, kelvin, tint in [(0, .1, 5200, 0), (n//2, .4, 5650, 5), (n-1, .2, 5350, 2)]:
            values = {j: tuple(map(float, single(block, f'TAG {t} {i} {j} ').split(',')))
                      for j in (256, 257, 50728, 50730, 50718)}
            require(values[50730] == (ev,), 'ignored exposure')
            # The long PowerShell log prints decimal ratios, not the original rational pairs.
            neutral = expected_neutral(kelvin, tint)
            require(len(values[50728]) == 3 and all(abs(x-y) <= 1e-12
                    for x, y in zip(values[50728], neutral)), f'wrong white balance at frame {i}')
            require(values[256] == (pins['width'],) and values[257] == (pins['height'],)
                    and pins['width'] > 0 and pins['height'] > 0 and
                    values[50718] == tuple(pins['scale']) and len(values[50718]) == 2 and
                    all(math.isfinite(x) and x > 0 for x in values[50718]), 'geometry')
            tags.append(values)
        require(len({r[50728] for r in tags}) == 3, 'constant white balance')
        proof = (record, grade, fp, tags, hashes)
        if reference is None:
            reference = proof
        if reference != proof:
            changed = next((i for i, (a, b) in enumerate(zip(reference[-1], hashes)) if a != b), None)
            raise ValueError(f'output differs trial {t}, first DNG {changed}, check grade and tags')
        runs.append(dict(arm=arm, wall=elapsed, sequence=seq, setup=app-seq, read=stages[0],
                         dual_iso=stages[1], raw=stages[2], encode=stages[3], write=stages[4],
                         frame=stages[5]))
    medians = {a: {k: median(r[k] for r in runs if r['arm'] == a)
                   for k in runs[0] if k != 'arm'} for a in ['cpu', 'gpu']}
    return dict(runs=runs, medians=medians, tags=reference[-2], rawlevels=reference[0],
                dng_set=hashlib.sha256(''.join(reference[-1]).encode('ascii')).hexdigest())
