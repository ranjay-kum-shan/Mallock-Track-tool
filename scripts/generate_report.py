#!/usr/bin/env python3
"""
generate_report.py -- Automated interactive HTML leak analysis report.

Reads malloc_track output files, resolves addresses to source code via
addr2line, and produces a self-contained interactive HTML dashboard.

Usage:
    python3 scripts/generate_report.py
    python3 scripts/generate_report.py -l logs/ -b binaries/myapp.debug
    python3 scripts/generate_report.py -o docs/leak_report.html

Requirements:
    - Python 3.6+
    - addr2line in PATH for source resolution
    - malloc_track output files in logs/ directory
"""

import os, sys, re, json, shutil, subprocess, argparse, html
from pathlib import Path
from datetime import datetime
from collections import defaultdict

# ─────────────────────────────────────────────────────────────────────────
# PARSING
# ─────────────────────────────────────────────────────────────────────────

def parse_maps(path, main_module_hint=None):
    """Parse malloc_track_maps.txt -> (pie_base, [(start, end, name), ...])."""
    entries = []
    raw_entries = []
    pie_base = 0
    if not os.path.isfile(path):
        return pie_base, entries
    with open(path, 'r', errors='replace') as f:
        for line in f:
            m = re.match(r'^\s*([0-9a-f]+)-([0-9a-f]+)\s+(\S+)\s+\S+\s+\S+\s+\S+\s+(.*)', line.strip())
            if not m:
                continue
            start = int(m.group(1), 16)
            end = int(m.group(2), 16)
            perms = m.group(3)
            name = m.group(4).strip()
            raw_entries.append((start, end, perms, name))

    for start, end, perms, name in raw_entries:
        entries.append((start, end, name))

    for start, _end, perms, name in raw_entries:
        if 'x' not in perms:
            continue
        module_name = os.path.basename(name) if name else ''
        if main_module_hint:
            if module_name == main_module_hint:
                pie_base = start
                break
        elif name.startswith('/'):
            pie_base = start
            break
    return pie_base, entries


def addr_to_module(addr_int, map_entries):
    """Return the module name for a runtime address."""
    for start, end, name in map_entries:
        if start <= addr_int < end:
            return os.path.basename(name) if name else '???'
    return '???'


def auto_detect_binary(project_root):
    """Try to locate a likely unstripped binary for addr2line resolution."""
    candidates = []
    env_binary = os.environ.get('HEAP_REAPER_BINARY')
    if env_binary:
        candidates.append(Path(env_binary))

    search_roots = [project_root / 'binaries', project_root / 'eagle_binaries', project_root]
    patterns = ['*_unstripped', '*.debug', '*.elf', '*.out']
    for root in search_roots:
        if not root.is_dir():
            continue
        for pattern in patterns:
            candidates.extend(sorted(root.glob(pattern)))

    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def guess_main_module(map_entries):
    """Best-effort guess for the main executable basename from /proc/self/maps."""
    for _start, _end, name in map_entries:
        module_name = os.path.basename(name) if name else ''
        if module_name and not module_name.startswith('lib') and '.so' not in module_name:
            return module_name
    for _start, _end, name in map_entries:
        module_name = os.path.basename(name) if name else ''
        if module_name and module_name != '???':
            return module_name
    return None


def should_resolve_module(module_name, main_module_name):
    """Decide whether an address should be resolved against the supplied binary."""
    if module_name == '???':
        return True
    if not main_module_name:
        return True
    return module_name == main_module_name


def parse_snapshots(text):
    """Parse all snapshots from log or dump text. Returns list of snapshot dicts."""
    snapshots = []
    # Split on separator lines
    blocks = re.split(r'={60,}', text)

    current_snap = None
    for block in blocks:
        # Look for snapshot header
        hdr = re.search(r'SNAPSHOT\s+#(\d+)', block)
        if hdr:
            snap_num = int(hdr.group(1))
            # Parse elapsed
            em = re.search(r'(?:Elapsed|Uptime):\s*(\d+)m\s*(\d+)s', block)
            elapsed = int(em.group(1)) * 60 + int(em.group(2)) if em else 0
            # Parse VmData (old: "61108 kB", new: "59.7 MB")
            vm = re.search(r'VmData:\s*([\d,.]+)\s*(kB|KB|MB)', block)
            vmdata_kb = 0
            if vm:
                val = float(vm.group(1).replace(',', ''))
                if vm.group(2) == 'MB':
                    vmdata_kb = int(val * 1024)
                else:
                    vmdata_kb = int(val)
            # Parse allocs/frees
            al = re.search(r'(?:Total\s+)?[Aa]llocs:\s*([\d,]+)', block)
            fr = re.search(r'(?:Total\s+)?[Ff]rees(?:\s+tracked)?:\s*([\d,]+)', block)
            pm = re.search(r'(?:PtrMap\s+used|Live\s+ptrs):\s*([\d,]+)', block)
            ev = re.search(r'Evictions:\s*([\d,]+)', block)

            total_allocs = int(al.group(1).replace(',', '')) if al else 0
            total_frees = int(fr.group(1).replace(',', '')) if fr else 0
            pmap_used = int(pm.group(1).replace(',', '')) if pm else 0
            evictions = int(ev.group(1).replace(',', '')) if ev else 0

            # Health status
            health = 'BASELINE'
            if 'HEALTHY' in block:
                health = 'HEALTHY'
            elif 'ATTENTION' in block:
                health = 'ATTENTION'
            elif 'LEAK' in block.upper() and 'LEAK:' in block:
                health = 'LEAKS'

            current_snap = {
                'num': snap_num, 'elapsed': elapsed, 'vmdata_kb': vmdata_kb,
                'total_allocs': total_allocs, 'total_frees': total_frees,
                'pmap_used': pmap_used, 'evictions': evictions,
                'health': health, 'callers': []
            }
            snapshots.append(current_snap)

        # Parse caller rows (both old and new format)
        if current_snap is not None:
            # Old format: "  0x00beb2e8  4506 +4506  1441824 +1441824  16750  12244  196  ok"
            for m in re.finditer(
                r'^\s+(?:\d+\s+)?(0x[0-9a-f]{6,10})\s+(.+)$',
                block, re.MULTILINE
            ):
                addr = m.group(1)
                rest = m.group(2).strip()
                # Skip non-data lines (header lines, resolve hints)
                if rest.startswith('(') or 'addr2line' in rest or 'LD_PRELOAD' in rest:
                    continue
                if rest.startswith('=') or rest.startswith('-'):
                    continue

                # Extract all numeric tokens (strip commas, KB/MB suffixes)
                raw_tokens = re.findall(r'[+-]?[\d,]+(?:\.\d+)?(?:\s*(?:KB|MB|B|%))?', rest)
                nums = []
                for t in raw_tokens:
                    clean = t.replace(',', '').strip()
                    clean = re.sub(r'\s*(KB|MB|B|%)\s*$', '', clean)
                    if clean == '--':
                        nums.append(0)
                    else:
                        try:
                            nums.append(int(float(clean)))
                        except ValueError:
                            pass

                # Determine status text
                status = 'ok'
                if '*** LEAK ***' in rest:
                    status = 'LEAK'
                elif '* suspect *' in rest:
                    status = 'suspect'
                elif '~ growing ~' in rest:
                    status = 'growing'
                elif 'baseline' in rest.lower():
                    status = 'baseline'

                # Module name (new format has it, old doesn't)
                first_token = rest.split()[0] if rest.split() else ''
                module = first_token if first_token and not re.match(r'[+\-\d]', first_token) else ''

                # Map tokens to fields based on count
                # Old format gives ~7 nums: live_cnt, d_cnt, live_bytes, d_bytes, allocs, frees, avg
                # New format may vary but we take what we can
                caller = {
                    'addr': addr, 'module': module, 'status': status,
                    'live_count': nums[0] if len(nums) > 0 else 0,
                    'delta_count': nums[1] if len(nums) > 1 else 0,
                    'live_bytes': nums[2] if len(nums) > 2 else 0,
                    'delta_bytes': nums[3] if len(nums) > 3 else 0,
                    'alloc_count': nums[4] if len(nums) > 4 else 0,
                    'free_count': nums[5] if len(nums) > 5 else 0,
                    'avg_size': nums[6] if len(nums) > 6 else 0,
                }
                current_snap['callers'].append(caller)

    return snapshots


def parse_backtraces(path):
    """Parse malloc_track_btrace.txt -> list of BT entries."""
    entries = []
    if not os.path.isfile(path):
        return entries
    with open(path, 'r', errors='replace') as f:
        text = f.read()

    for block in re.split(r'\n(?=(?:BT|TGT)#\d+)', text):
        hdr = re.match(r'(BT|TGT)#(\d+)\s+alloc#(\d+)\s+caller=(0x[0-9a-f]+).*?sz=(\d+)\s+depth=(\d+)', block)
        if not hdr:
            continue
        entry = {
            'type': hdr.group(1),
            'num': int(hdr.group(2)),
            'alloc_num': int(hdr.group(3)),
            'caller': hdr.group(4),
            'size': int(hdr.group(5)),
            'depth': int(hdr.group(6)),
            'frames': []
        }
        for fm in re.finditer(r'\[(\d+)\]\s+(0x[0-9a-f]+)\s+(\S+)\+(0x[0-9a-f]+)', block):
            entry['frames'].append({
                'idx': int(fm.group(1)),
                'addr': fm.group(2),
                'module': fm.group(3),
                'offset': fm.group(4)
            })
        entries.append(entry)
    return entries


# ─────────────────────────────────────────────────────────────────────────
# ADDRESS RESOLUTION
# ─────────────────────────────────────────────────────────────────────────

def find_addr2line():
    """Find ARM addr2line in PATH."""
    for name in ['aarch64-linux-gnu-addr2line', 'arm-fslc-linux-gnueabi-addr2line',
                  'arm-poky-linux-gnueabi-addr2line', 'arm-linux-gnueabi-addr2line',
                  'arm-linux-gnueabihf-addr2line', 'addr2line']:
        try:
            subprocess.run([name, '--version'], capture_output=True, timeout=5)
            return name
        except (FileNotFoundError, subprocess.TimeoutExpired):
            continue
    return None


def prompts_enabled(no_prompt):
    return (not no_prompt and not os.environ.get('HEAP_REAPER_NO_PROMPT')
            and sys.stdin.isatty() and sys.stdout.isatty())


def apply_toolchain_path_hint(hint, current_addr2line=None):
    """Apply a toolchain bin dir or addr2line override."""
    if not hint:
        return current_addr2line

    path = Path(hint).expanduser()
    if path.is_dir():
        os.environ['PATH'] = str(path) + os.pathsep + os.environ.get('PATH', '')
        return None
    if path.is_file() and os.access(path, os.X_OK):
        os.environ['PATH'] = str(path.parent) + os.pathsep + os.environ.get('PATH', '')
        return str(path)

    resolved = shutil.which(hint)
    if resolved:
        return hint

    raise FileNotFoundError(f'Toolchain path not found: {hint}')


def normalize_addr2line_command(command):
    """Return a usable addr2line command or None if it cannot be found."""
    if not command:
        return None

    path = Path(command).expanduser()
    if path.is_file() and os.access(path, os.X_OK):
        return str(path)

    resolved = shutil.which(command)
    if resolved:
        return command

    return None


def confirm_resolution_inputs(binary, addr2line_cmd, module_hint, no_prompt, module_was_explicit):
    """Confirm or override detected binary/addr2line settings for interactive runs."""
    if not prompts_enabled(no_prompt):
        return binary, addr2line_cmd, module_hint

    current_binary = binary
    current_addr2line = normalize_addr2line_command(addr2line_cmd)
    current_module = module_hint

    while True:
        binary_valid = bool(current_binary and current_binary.is_file())
        addr2line_valid = bool(normalize_addr2line_command(current_addr2line))

        if binary_valid and not current_module and not module_was_explicit:
            current_module = current_binary.name

        if binary_valid and addr2line_valid:
            resolved_addr2line = shutil.which(current_addr2line) or current_addr2line
            print('\n  Detected resolution settings:')
            print(f'    Binary:    {current_binary}')
            print(f'    Addr2line: {resolved_addr2line}')
            print(f'    Module:    {current_module or "<auto>"}')
            answer = input('  Use these resolution settings? [Y/n]: ').strip().lower()
            if answer in ('', 'y', 'yes'):
                return current_binary, current_addr2line, current_module
            if answer not in ('n', 'no'):
                print('  Please answer Y or N.', file=sys.stderr)
                continue
        else:
            if not binary_valid:
                print('\n  No valid binary found for resolution.')
            if not addr2line_valid:
                print('  No addr2line found in PATH.')

        binary_hint = input('  Alternate binary path [Enter to keep current]: ').strip()
        if binary_hint:
            candidate = Path(binary_hint).expanduser()
            if candidate.is_file():
                current_binary = candidate
                if not module_was_explicit:
                    current_module = candidate.name
            else:
                print(f'  WARNING: Binary not found: {candidate}', file=sys.stderr)

        toolchain_hint = input('  Alternate toolchain bin directory or addr2line path [Enter to keep current]: ').strip()
        if toolchain_hint:
            try:
                current_addr2line = apply_toolchain_path_hint(toolchain_hint, current_addr2line)
            except FileNotFoundError as exc:
                print(f'  WARNING: {exc}', file=sys.stderr)
                current_addr2line = None

        current_addr2line = normalize_addr2line_command(current_addr2line)
        if not current_addr2line:
            current_addr2line = find_addr2line()

        if current_binary and current_binary.is_file() and current_addr2line:
            continue

        answer = input('  Continue without address resolution? [y/N]: ').strip().lower()
        if answer in ('y', 'yes'):
            return current_binary, None, current_module


def resolve_addresses(addrs, binary_path, pie_base, addr2line_cmd):
    """Resolve a set of hex addresses -> {addr: {'func': ..., 'loc': ...}}."""
    result = {}
    if not addr2line_cmd or not os.path.isfile(binary_path):
        for a in addrs:
            result[a] = {'func': '???', 'loc': '???'}
        return result

    # Batch resolve: pass all addresses at once
    file_addrs = []
    addr_list = list(addrs)
    for a in addr_list:
        runtime = int(a, 16)
        if pie_base > 0 and runtime > pie_base:
            file_addrs.append('0x{:x}'.format(runtime - pie_base))
        else:
            file_addrs.append(a)

    try:
        proc = subprocess.run(
            [addr2line_cmd, '-e', binary_path, '-f', '-C'] + file_addrs,
            capture_output=True, text=True, timeout=30
        )
        lines = proc.stdout.strip().split('\n')
        for i, a in enumerate(addr_list):
            func = lines[i * 2] if i * 2 < len(lines) else '??'
            loc = lines[i * 2 + 1] if i * 2 + 1 < len(lines) else '??'
            result[a] = {'func': func, 'loc': loc}
    except Exception as e:
        print(f'  Warning: addr2line failed: {e}', file=sys.stderr)
        for a in addr_list:
            result[a] = {'func': '???', 'loc': '???'}

    return result


# ─────────────────────────────────────────────────────────────────────────
# SVG TREND CHART
# ─────────────────────────────────────────────────────────────────────────

CHART_COLORS = ['#ff4757', '#00d2ff', '#2ed573', '#ffa502', '#bc8cff',
                '#ff6b81', '#39d2c0', '#79c0ff', '#d2a8ff', '#ffd93d']

def generate_trend_svg(snapshots, addr_names, width=880, height=320):
    """Generate an SVG line chart of live_bytes over snapshots for top callers."""
    if len(snapshots) < 2:
        return '<div style="text-align:center;color:#6b7f99;padding:40px;">Need 2+ snapshots for trend chart. Run longer and collect more data.</div>'

    # Gather series: {addr -> [bytes_at_snap0, bytes_at_snap1, ...]}
    all_addrs = set()
    for s in snapshots:
        for c in s['callers']:
            all_addrs.add(c['addr'])

    # Pick top 8 by max live_bytes
    max_bytes = {}
    for a in all_addrs:
        max_bytes[a] = max(
            (c['live_bytes'] for s in snapshots for c in s['callers'] if c['addr'] == a),
            default=0
        )
    top_addrs = sorted(all_addrs, key=lambda a: max_bytes[a], reverse=True)[:8]

    series = {}
    for a in top_addrs:
        series[a] = []
        for s in snapshots:
            val = 0
            for c in s['callers']:
                if c['addr'] == a:
                    val = c['live_bytes']
                    break
            series[a].append(val)

    # Also VmData trend
    vmdata = [s['vmdata_kb'] * 1024 for s in snapshots]

    # Scales
    margin = {'top': 30, 'right': 20, 'bottom': 40, 'left': 70}
    pw = width - margin['left'] - margin['right']
    ph = height - margin['top'] - margin['bottom']
    n = len(snapshots)
    all_vals = [v for s in series.values() for v in s]
    y_max = max(all_vals) if all_vals else 1
    if y_max == 0:
        y_max = 1

    def sx(i):
        return margin['left'] + (i / max(n - 1, 1)) * pw

    def sy(v):
        return margin['top'] + ph - (v / y_max) * ph

    svg = [f'<svg width="{width}" height="{height}" style="background:#0d1220;border:1px solid #1e2d4a;border-radius:6px;">']

    # Grid lines
    for i in range(5):
        yy = margin['top'] + ph * i / 4
        val = y_max * (4 - i) / 4
        label = f'{val / 1024:.0f} KB' if val < 1048576 else f'{val / 1048576:.1f} MB'
        svg.append(f'<line x1="{margin["left"]}" y1="{yy}" x2="{width - margin["right"]}" y2="{yy}" stroke="#1a2540" stroke-dasharray="3"/>')
        svg.append(f'<text x="{margin["left"] - 6}" y="{yy + 4}" text-anchor="end" font-size="10" fill="#6b7f99">{label}</text>')

    # X axis labels
    for i in range(n):
        x = sx(i)
        svg.append(f'<text x="{x}" y="{height - 10}" text-anchor="middle" font-size="10" fill="#6b7f99">#{snapshots[i]["num"]}</text>')

    # Lines
    for idx, addr in enumerate(top_addrs):
        color = CHART_COLORS[idx % len(CHART_COLORS)]
        points = ' '.join(f'{sx(i)},{sy(v)}' for i, v in enumerate(series[addr]))
        svg.append(f'<polyline points="{points}" fill="none" stroke="{color}" stroke-width="2"/>')
        # Dots
        for i, v in enumerate(series[addr]):
            svg.append(f'<circle cx="{sx(i)}" cy="{sy(v)}" r="3" fill="{color}"/>')

    # Axis labels
    svg.append(f'<text x="{width // 2}" y="{height - 2}" text-anchor="middle" font-size="11" fill="#6b7f99">Snapshot</text>')

    svg.append('</svg>')

    # Legend
    legend = ['<div style="display:flex;flex-wrap:wrap;gap:12px;justify-content:center;margin-top:8px;">']
    for idx, addr in enumerate(top_addrs):
        color = CHART_COLORS[idx % len(CHART_COLORS)]
        name = addr_names.get(addr, {}).get('func', addr)
        if name == '??' or name == '???':
            name = addr
        short = name[:35] + '...' if len(name) > 35 else name
        legend.append(f'<span style="font-size:11px;color:{color};">&#9632; {html.escape(short)}</span>')
    legend.append('</div>')

    return '\n'.join(svg) + '\n'.join(legend)


# ─────────────────────────────────────────────────────────────────────────
# HTML REPORT GENERATION
# ─────────────────────────────────────────────────────────────────────────

def fmt_num(n):
    """Format number with commas: 1441824 -> 1,441,824"""
    return f'{n:,}'

def fmt_bytes(b):
    """Human-readable bytes: 1441824 -> '1,408 KB'"""
    if b >= 1048576:
        return f'{b / 1048576:,.1f} MB'
    kb = b // 1024 or (1 if b > 0 else 0)
    return f'{kb:,} KB'

def status_color(status):
    s = status.lower()
    if 'leak' in s: return '#ff4757'
    if 'suspect' in s: return '#ffa502'
    if 'growing' in s: return '#d29922'
    if 'baseline' in s: return '#6b7f99'
    return '#2ed573'

def status_bg(status):
    s = status.lower()
    if 'leak' in s: return 'rgba(255,71,87,0.12)'
    if 'suspect' in s: return 'rgba(255,165,2,0.12)'
    if 'growing' in s: return 'rgba(210,153,34,0.12)'
    return 'transparent'


def generate_html(snapshots, backtraces, addr_map, maps_info, raw_files, output_path):
    """Generate the complete HTML report."""
    pie_base, map_entries = maps_info
    latest = snapshots[-1] if snapshots else None
    gen_time = datetime.now().strftime('%Y-%m-%d %H:%M:%S')

    # Resolve modules for all caller addresses
    for s in snapshots:
        for c in s['callers']:
            if not c['module']:
                c['module'] = addr_to_module(int(c['addr'], 16), map_entries)

    # Group backtraces by caller
    bt_by_caller = defaultdict(list)
    for bt in backtraces:
        bt_by_caller[bt['caller']].append(bt)

    # Trend SVG
    trend_svg = generate_trend_svg(snapshots, addr_map)

    # ── Build HTML ──
    h = []
    h.append('''<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<title>heap-reaper — Leak Analysis Report</title>
<style>
:root{--bg:#0a0e17;--surface:#111827;--surface2:#131b2e;--border:#1e2d4a;--text:#c8d6e5;--dim:#6b7f99;--bright:#f0f6fc;--red:#ff4757;--green:#2ed573;--yellow:#ffa502;--blue:#00d2ff;--purple:#bc8cff;}
*{margin:0;padding:0;box-sizing:border-box;}
body{background:var(--bg);color:var(--text);font-family:'Segoe UI',system-ui,sans-serif;}
.header{background:linear-gradient(135deg,#0d1220,#111827,#0a1628);border-bottom:1px solid var(--border);padding:16px 24px;text-align:center;}
.header h1{font-size:20px;color:var(--blue);font-weight:700;}
.header .sub{color:var(--dim);font-size:12px;margin-top:4px;}
.nav{display:flex;justify-content:center;gap:2px;padding:8px 12px;background:var(--surface);border-bottom:1px solid var(--border);position:sticky;top:0;z-index:100;flex-wrap:wrap;}
.nav-btn{padding:8px 14px;border-radius:6px;border:1px solid var(--border);background:transparent;color:var(--dim);cursor:pointer;font-size:12px;font-weight:500;transition:all .15s;font-family:inherit;}
.nav-btn:hover{border-color:var(--blue);color:var(--text);background:rgba(0,210,255,0.05);}
.nav-btn.active{background:var(--blue);border-color:var(--blue);color:#000;font-weight:600;}
.panel{display:none;padding:20px 24px;max-width:1400px;margin:0 auto;}
.panel.active{display:block;}
.cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(160px,1fr));gap:10px;margin:16px 0;}
.card{background:var(--surface2);border:1px solid var(--border);border-radius:8px;padding:14px;text-align:center;}
.card .label{font-size:10px;color:var(--dim);text-transform:uppercase;letter-spacing:0.5px;margin-bottom:4px;}
.card .value{font-size:22px;font-weight:700;}
.card .detail{font-size:11px;color:var(--dim);margin-top:4px;}
table{width:100%;border-collapse:collapse;font-size:12px;margin:12px 0;}
th{background:var(--surface2);color:var(--dim);padding:8px 10px;text-align:left;border-bottom:1px solid var(--border);font-size:10px;text-transform:uppercase;letter-spacing:0.5px;position:sticky;top:42px;z-index:10;}
td{padding:7px 10px;border-bottom:1px solid #0d1220;font-family:'Cascadia Code','Fira Code',Consolas,monospace;font-size:11px;}
tr:hover td{background:var(--surface2);}
tr.row-leak{background:rgba(255,71,87,0.06);}
tr.row-suspect{background:rgba(255,165,2,0.06);}
tr.row-growing{background:rgba(210,153,34,0.06);}
.badge{font-size:10px;padding:2px 8px;border-radius:10px;font-weight:600;display:inline-block;}
.badge-leak{background:rgba(255,71,87,0.15);color:var(--red);border:1px solid rgba(255,71,87,0.3);}
.badge-suspect{background:rgba(255,165,2,0.15);color:var(--yellow);border:1px solid rgba(255,165,2,0.3);}
.badge-growing{background:rgba(210,153,34,0.15);color:#d29922;border:1px solid rgba(210,153,34,0.3);}
.badge-ok{background:rgba(46,213,115,0.15);color:var(--green);border:1px solid rgba(46,213,115,0.3);}
.badge-baseline{background:rgba(107,127,153,0.15);color:var(--dim);border:1px solid rgba(107,127,153,0.3);}
.bt-section{margin:8px 0;padding:10px 14px;background:var(--surface2);border:1px solid var(--border);border-radius:6px;}
.bt-header{cursor:pointer;font-size:12px;color:var(--blue);font-weight:600;user-select:none;}
.bt-header:hover{color:var(--bright);}
.bt-body{display:none;margin-top:8px;font-family:'Cascadia Code',Consolas,monospace;font-size:11px;line-height:1.8;}
.bt-body.open{display:block;}
.bt-frame{padding:2px 0;}
.bt-frame .mod{color:var(--purple);}
.bt-frame .func{color:var(--green);}
.bt-frame .loc{color:var(--dim);}
.bt-frame .idx{color:var(--dim);display:inline-block;width:24px;}
.raw-pre{background:#060a12;border:1px solid var(--border);border-radius:6px;padding:12px;font-family:'Cascadia Code',Consolas,monospace;font-size:11px;line-height:1.6;max-height:600px;overflow:auto;white-space:pre-wrap;word-break:break-all;}
.raw-tabs{display:flex;gap:4px;margin-bottom:10px;}
.raw-tab{padding:6px 12px;border-radius:4px;border:1px solid var(--border);background:transparent;color:var(--dim);cursor:pointer;font-size:11px;font-family:inherit;}
.raw-tab:hover{border-color:var(--blue);color:var(--text);}
.raw-tab.active{background:var(--blue);color:#000;border-color:var(--blue);}
.search-box{padding:6px 12px;border:1px solid var(--border);border-radius:4px;background:var(--surface2);color:var(--text);font-size:12px;width:250px;font-family:inherit;}
.search-box:focus{outline:none;border-color:var(--blue);}
.section-title{font-size:14px;color:var(--bright);font-weight:600;margin:16px 0 8px;display:flex;align-items:center;gap:8px;}
.callout{padding:12px 16px;border-radius:8px;margin:12px 0;font-size:13px;line-height:1.5;}
.callout-blue{background:rgba(0,210,255,0.08);border-left:3px solid var(--blue);}
.callout-red{background:rgba(255,71,87,0.10);border-left:3px solid var(--red);}
.callout-green{background:rgba(46,213,115,0.10);border-left:3px solid var(--green);}
.num-r{text-align:right;font-variant-numeric:tabular-nums;}
.pct-bar{display:inline-block;height:10px;border-radius:2px;vertical-align:middle;margin-left:4px;}
@media(max-width:900px){.cards{grid-template-columns:repeat(2,1fr);}}
</style>
</head>
<body>
''')

    # ── Header ──
    snap_info = f'Snapshot #{latest["num"]}' if latest else 'No data'
    elapsed_str = f'{latest["elapsed"] // 60}m {latest["elapsed"] % 60}s' if latest else '--'
    vmdata_str = fmt_bytes(latest['vmdata_kb'] * 1024) if latest else '--'
    h.append(f'''<div class="header">
<h1>heap-reaper — Leak Analysis Report</h1>
<div class="sub">Generated: {gen_time} &bull; {snap_info} &bull; Uptime: {elapsed_str} &bull; VmData: {vmdata_str}</div>
</div>''')

    # ── Navigation ──
    h.append('''<div class="nav">
<button class="nav-btn active" onclick="showTab(0)">Dashboard</button>
<button class="nav-btn" onclick="showTab(1)">Callers</button>
<button class="nav-btn" onclick="showTab(2)">Trends</button>
<button class="nav-btn" onclick="showTab(3)">Backtraces</button>
<button class="nav-btn" onclick="showTab(4)">Raw Logs</button>
</div>''')

    # ══════════════════════════════════════════════════════════════
    # TAB 0: DASHBOARD
    # ══════════════════════════════════════════════════════════════
    h.append('<div class="panel active" id="panel-0">')
    if latest:
        free_pct = (latest['total_frees'] * 100 // latest['total_allocs']) if latest['total_allocs'] else 0
        health = latest['health']
        health_color = {'HEALTHY': '#2ed573', 'BASELINE': '#6b7f99', 'ATTENTION': '#ffa502', 'LEAKS': '#ff4757'}.get(health, '#6b7f99')
        h.append(f'''<div class="cards">
<div class="card"><div class="label">Total Allocs</div><div class="value" style="color:var(--blue)">{fmt_num(latest["total_allocs"])}</div></div>
<div class="card"><div class="label">Total Frees</div><div class="value" style="color:var(--green)">{fmt_num(latest["total_frees"])}</div><div class="detail">{free_pct}% freed</div></div>
<div class="card"><div class="label">Live Pointers</div><div class="value" style="color:var(--yellow)">{fmt_num(latest["pmap_used"])}</div></div>
<div class="card"><div class="label">VmData</div><div class="value" style="color:var(--text)">{vmdata_str}</div></div>
<div class="card"><div class="label">Evictions</div><div class="value" style="color:{"var(--green)" if latest["evictions"]==0 else "var(--red)"}">{fmt_num(latest["evictions"])}</div></div>
<div class="card"><div class="label">Status</div><div class="value" style="color:{health_color}">{health}</div><div class="detail">Snapshot #{latest["num"]}</div></div>
</div>''')

        # Top leakers mini-table
        h.append('<div class="section-title">Top Callers (by live bytes)</div>')
        h.append('<table><thead><tr>')
        h.append('<th>#</th><th>Address</th><th>Function</th><th>Module</th>')
        h.append('<th class="num-r">Live</th><th class="num-r">Bytes</th>')
        h.append('<th class="num-r">Allocs</th><th class="num-r">Free%</th><th>Status</th></tr></thead><tbody>')
        for i, c in enumerate(latest['callers'][:15]):
            info = addr_map.get(c['addr'], {'func': '???', 'loc': '???'})
            func_display = info['func'] if info['func'] not in ('??', '???') else c['addr']
            fp = (c['free_count'] * 100 // c['alloc_count']) if c['alloc_count'] else 0
            row_cls = f'row-{c["status"].lower()}' if c['status'].lower() in ('leak', 'suspect', 'growing') else ''
            badge_cls = f'badge-{c["status"].lower()}'
            sc = status_color(c['status'])
            h.append(f'<tr class="{row_cls}"><td>{i+1}</td><td>{c["addr"]}</td>')
            h.append(f'<td style="color:{sc};font-weight:600;" title="{html.escape(info["loc"])}">{html.escape(func_display)}</td>')
            h.append(f'<td style="color:var(--purple)">{html.escape(c["module"])}</td>')
            h.append(f'<td class="num-r">{fmt_num(c["live_count"])}</td>')
            h.append(f'<td class="num-r">{fmt_bytes(c["live_bytes"])}</td>')
            h.append(f'<td class="num-r">{fmt_num(c["alloc_count"])}</td>')
            h.append(f'<td class="num-r">{fp}%<span class="pct-bar" style="width:{fp//2}px;background:{"var(--green)" if fp > 80 else "var(--yellow)" if fp > 50 else "var(--red)"}"></span></td>')
            h.append(f'<td><span class="badge {badge_cls}">{c["status"]}</span></td></tr>')
        h.append('</tbody></table>')
    else:
        h.append('<div class="callout callout-blue">No snapshot data found. Check that log files exist in the logs/ directory.</div>')
    h.append('</div>')

    # ══════════════════════════════════════════════════════════════
    # TAB 1: CALLERS (full table)
    # ══════════════════════════════════════════════════════════════
    h.append('<div class="panel" id="panel-1">')
    h.append('<div class="section-title">All Callers &mdash; Detailed View</div>')
    h.append('<div style="margin:8px 0"><input class="search-box" id="caller-search" placeholder="Search by function name, address, or module..." oninput="filterCallers()"></div>')
    if latest:
        h.append('<table id="callers-table"><thead><tr>')
        h.append('<th>#</th><th>Address</th><th>Function</th><th>Source Location</th><th>Module</th>')
        h.append('<th class="num-r">Live Cnt</th><th class="num-r">&#916; Cnt</th>')
        h.append('<th class="num-r">Live Size</th><th class="num-r">&#916; Size</th>')
        h.append('<th class="num-r">Allocs</th><th class="num-r">Frees</th>')
        h.append('<th class="num-r">Free%</th><th class="num-r">Avg Sz</th><th>Status</th></tr></thead><tbody>')
        for i, c in enumerate(latest['callers']):
            info = addr_map.get(c['addr'], {'func': '???', 'loc': '???'})
            func_display = info['func'] if info['func'] not in ('??', '???') else ''
            loc_display = info['loc'] if info['loc'] not in ('??', '???', '??:0') else ''
            fp = (c['free_count'] * 100 // c['alloc_count']) if c['alloc_count'] else 0
            row_cls = f'row-{c["status"].lower()}' if c['status'].lower() in ('leak', 'suspect', 'growing') else ''
            badge_cls = f'badge-{c["status"].lower()}'
            sc = status_color(c['status'])
            d_cnt = f'+{c["delta_count"]:,}' if c["delta_count"] > 0 else (f'{c["delta_count"]:,}' if c["delta_count"] < 0 else '--')
            d_bytes = ''
            if c['delta_bytes'] > 0:
                d_bytes = f'+{fmt_bytes(c["delta_bytes"])}'
            elif c['delta_bytes'] < 0:
                d_bytes = f'-{fmt_bytes(abs(c["delta_bytes"]))}'
            else:
                d_bytes = '--'
            h.append(f'<tr class="{row_cls} caller-row" data-search="{c["addr"]} {html.escape(func_display.lower())} {html.escape(c["module"].lower())}">')
            h.append(f'<td>{i+1}</td><td>{c["addr"]}</td>')
            h.append(f'<td style="color:{sc};font-weight:600;">{html.escape(func_display) or "&mdash;"}</td>')
            h.append(f'<td style="color:var(--dim);font-size:10px;">{html.escape(loc_display) or "&mdash;"}</td>')
            h.append(f'<td style="color:var(--purple)">{html.escape(c["module"])}</td>')
            h.append(f'<td class="num-r">{fmt_num(c["live_count"])}</td>')
            h.append(f'<td class="num-r">{d_cnt}</td>')
            h.append(f'<td class="num-r">{fmt_bytes(c["live_bytes"])}</td>')
            h.append(f'<td class="num-r" style="color:{sc}">{d_bytes}</td>')
            h.append(f'<td class="num-r">{fmt_num(c["alloc_count"])}</td>')
            h.append(f'<td class="num-r">{fmt_num(c["free_count"])}</td>')
            h.append(f'<td class="num-r">{fp}%</td>')
            h.append(f'<td class="num-r">{fmt_bytes(c["avg_size"])}</td>')
            h.append(f'<td><span class="badge {badge_cls}">{c["status"]}</span></td></tr>')
        h.append('</tbody></table>')
    h.append('</div>')

    # ══════════════════════════════════════════════════════════════
    # TAB 2: TRENDS
    # ══════════════════════════════════════════════════════════════
    h.append('<div class="panel" id="panel-2">')
    h.append('<div class="section-title">Memory Trends Across Snapshots</div>')
    h.append(f'<div class="callout callout-blue">{len(snapshots)} snapshot(s) available. Top callers by live bytes shown.</div>')
    h.append(trend_svg)

    # VmData trend
    if len(snapshots) >= 2:
        h.append('<div class="section-title" style="margin-top:20px">VmData Trend</div>')
        vm_vals = [s['vmdata_kb'] for s in snapshots]
        vm_max = max(vm_vals) if vm_vals else 1
        h.append('<div style="display:flex;align-items:flex-end;gap:4px;height:120px;padding:10px;background:var(--surface2);border:1px solid var(--border);border-radius:6px;">')
        for i, v in enumerate(vm_vals):
            pct = (v / vm_max * 100) if vm_max else 0
            h.append(f'<div title="Snap #{snapshots[i]["num"]}: {v:,} KB" style="flex:1;background:linear-gradient(to top,#00d2ff44,#00d2ff);height:{pct}%;border-radius:3px 3px 0 0;min-width:8px;"></div>')
        h.append('</div>')
        h.append(f'<div style="display:flex;justify-content:space-between;font-size:10px;color:var(--dim);padding:0 10px;"><span>#{snapshots[0]["num"]}</span><span>#{snapshots[-1]["num"]}</span></div>')

    h.append('</div>')

    # ══════════════════════════════════════════════════════════════
    # TAB 3: BACKTRACES
    # ══════════════════════════════════════════════════════════════
    h.append('<div class="panel" id="panel-3">')
    h.append('<div class="section-title">Backtrace Samples</div>')
    if not backtraces:
        h.append('<div class="callout callout-blue">No backtraces found. Backtraces are sampled every N allocations into malloc_track_btrace.txt.</div>')
    else:
        # Group by caller, show top callers
        caller_counts = defaultdict(int)
        for bt in backtraces:
            caller_counts[bt['caller']] += 1
        sorted_callers = sorted(caller_counts.keys(), key=lambda a: caller_counts[a], reverse=True)

        h.append(f'<div class="callout callout-blue">{len(backtraces)} backtrace samples from {len(sorted_callers)} unique callers.</div>')

        for addr in sorted_callers[:20]:
            info = addr_map.get(addr, {'func': '???', 'loc': '???'})
            func_name = info['func'] if info['func'] not in ('??', '???') else addr
            count = caller_counts[addr]
            sample = bt_by_caller[addr][0]  # Show first sample

            h.append(f'<div class="bt-section">')
            h.append(f'<div class="bt-header" onclick="this.nextElementSibling.classList.toggle(\'open\')">')
            h.append(f'&#9654; {html.escape(func_name)} &mdash; <span style="color:var(--dim)">{addr}</span> &mdash; {count} sample(s), sz={sample["size"]}</div>')
            h.append(f'<div class="bt-body">')
            for frame in sample['frames']:
                # Resolve frame address
                finfo = addr_map.get(frame['addr'], {'func': '???', 'loc': '???'})
                fname = finfo['func'] if finfo['func'] not in ('??', '???') else ''
                h.append(f'<div class="bt-frame"><span class="idx">[{frame["idx"]}]</span> ')
                h.append(f'{frame["addr"]} &nbsp; <span class="mod">{html.escape(frame["module"])}</span>+{frame["offset"]}')
                if fname:
                    h.append(f' &nbsp; &#8594; <span class="func">{html.escape(fname)}</span>')
                    if finfo['loc'] not in ('??', '???', '??:0'):
                        h.append(f' <span class="loc">({html.escape(finfo["loc"])})</span>')
                h.append('</div>')
            h.append('</div></div>')

    h.append('</div>')

    # ══════════════════════════════════════════════════════════════
    # TAB 4: RAW LOGS
    # ══════════════════════════════════════════════════════════════
    h.append('<div class="panel" id="panel-4">')
    h.append('<div class="section-title">Raw Log Files</div>')
    h.append('<div class="raw-tabs">')
    raw_names = ['dump', 'log', 'btrace', 'maps', 'summary']
    for i, name in enumerate(raw_names):
        active = ' active' if i == 0 else ''
        h.append(f'<button class="raw-tab{active}" onclick="showRawTab({i})">{name}</button>')
    h.append('</div>')
    for i, name in enumerate(raw_names):
        content = raw_files.get(name, '(file not found)')
        display = 'block' if i == 0 else 'none'
        h.append(f'<pre class="raw-pre" id="raw-{i}" style="display:{display}">{html.escape(content)}</pre>')
    h.append('</div>')

    # ── JavaScript ──
    h.append('''<script>
function showTab(n){
  document.querySelectorAll('.panel').forEach((p,i)=>{p.classList.toggle('active',i===n);});
  document.querySelectorAll('.nav-btn').forEach((b,i)=>{b.classList.toggle('active',i===n);});
}
function showRawTab(n){
  document.querySelectorAll('.raw-pre').forEach((p,i)=>{p.style.display=i===n?'block':'none';});
  document.querySelectorAll('.raw-tab').forEach((b,i)=>{b.classList.toggle('active',i===n);});
}
function filterCallers(){
  var q=document.getElementById('caller-search').value.toLowerCase();
  document.querySelectorAll('.caller-row').forEach(r=>{
    r.style.display=r.getAttribute('data-search').includes(q)?'':'none';
  });
}
</script>''')

    h.append('</body></html>')
    return '\n'.join(h)


# ─────────────────────────────────────────────────────────────────────────
# MAIN
# ─────────────────────────────────────────────────────────────────────────

def main():
    parser = argparse.ArgumentParser(
        description='Generate interactive HTML leak analysis report from malloc_track output.',
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog='''Examples:
  python3 scripts/generate_report.py
  python3 scripts/generate_report.py -l logs/ -b binaries/myapp.debug
  python3 scripts/generate_report.py --toolchain-path /opt/sdk/bin
  python3 scripts/generate_report.py -o docs/my_report.html
''')
    parser.add_argument('-l', '--logs', default=None, help='Log files directory (default: auto-detect)')
    parser.add_argument('-b', '--binary', default=None, help='Unstripped binary for addr2line')
    parser.add_argument('-o', '--output', default=None, help='Output HTML path')
    parser.add_argument('-m', '--module', default=None, help='Main module name to match in malloc_track_maps.txt')
    parser.add_argument('--toolchain-path', default=None, help='Toolchain bin directory or addr2line path override')
    parser.add_argument('--addr2line', default=None, help='addr2line command override')
    parser.add_argument('--no-resolve', action='store_true', help='Skip addr2line resolution')
    parser.add_argument('--no-prompt', action='store_true', help='Skip interactive binary/toolchain confirmation')
    args = parser.parse_args()

    # Auto-detect paths relative to script location
    script_dir = Path(__file__).resolve().parent
    project_root = script_dir.parent

    logs_dir = Path(args.logs) if args.logs else project_root / 'logs'
    binary = Path(args.binary).expanduser() if args.binary else auto_detect_binary(project_root)
    output = Path(args.output) if args.output else project_root / 'docs' / 'leak_report.html'
    module_was_explicit = bool(args.module)

    a2l = normalize_addr2line_command(args.addr2line)
    if args.toolchain_path:
        try:
            a2l = apply_toolchain_path_hint(args.toolchain_path, a2l)
        except FileNotFoundError as exc:
            print(f'ERROR: {exc}', file=sys.stderr)
            sys.exit(1)
        a2l = normalize_addr2line_command(a2l)

    if not args.no_resolve:
        if not a2l:
            a2l = find_addr2line()
        binary, a2l, main_module_hint = confirm_resolution_inputs(
            binary, a2l, args.module or (binary.name if binary and binary.is_file() else None),
            args.no_prompt, module_was_explicit
        )
    else:
        main_module_hint = args.module or (binary.name if binary and binary.is_file() else None)

    print(f'  Project root: {project_root}')
    print(f'  Logs dir:     {logs_dir}')
    print(f'  Binary:       {binary if binary else "<not provided>"}')
    print(f'  Output:       {output}')
    print(f'  Module hint:  {main_module_hint or "<auto>"}')
    print()

    # ── Read raw files ──
    raw_files = {}
    file_map = {
        'dump': 'malloc_track_dump.txt',
        'log': 'malloc_track_log.txt',
        'btrace': 'malloc_track_btrace.txt',
        'maps': 'malloc_track_maps.txt',
        'summary': 'malloc_track_summary.txt',
    }
    for key, fname in file_map.items():
        fpath = logs_dir / fname
        if fpath.is_file():
            with open(fpath, 'r', errors='replace') as f:
                raw_files[key] = f.read()
            print(f'  Loaded: {fname} ({fpath.stat().st_size:,} bytes)')
        else:
            print(f'  Missing: {fname}')

    if 'dump' not in raw_files and 'log' not in raw_files:
        print('\nERROR: No dump or log files found. Nothing to report.')
        sys.exit(1)

    # ── Parse ──
    print('\n  Parsing snapshots...')
    # Use log file for multi-snapshot trend, dump for latest
    all_text = raw_files.get('log', '') + '\n' + raw_files.get('dump', '')
    snapshots = parse_snapshots(all_text)
    # Deduplicate by snapshot number (keep latest)
    seen = {}
    for s in snapshots:
        seen[s['num']] = s
    snapshots = sorted(seen.values(), key=lambda s: s['num'])
    print(f'  Found {len(snapshots)} snapshot(s)')

    print('  Parsing backtraces...')
    backtraces = parse_backtraces(str(logs_dir / 'malloc_track_btrace.txt'))
    print(f'  Found {len(backtraces)} backtrace sample(s)')

    print('  Parsing memory maps...')
    pie_base, map_entries = parse_maps(str(logs_dir / 'malloc_track_maps.txt'), main_module_hint)
    if pie_base:
        print(f'  PIE base: 0x{pie_base:08x}')
    print(f'  Map entries: {len(map_entries)}')

    if not main_module_hint:
        main_module_hint = guess_main_module(map_entries)
        if main_module_hint:
            print(f'  Main module:  {main_module_hint}')

    # ── Collect all addresses to resolve ──
    all_addrs = set()
    for s in snapshots:
        for c in s['callers']:
            a_int = int(c['addr'], 16)
            mod = addr_to_module(a_int, map_entries)
            if should_resolve_module(mod, main_module_hint):
                all_addrs.add(c['addr'])
    for bt in backtraces:
        for frame in bt['frames']:
            a_int = int(frame['addr'], 16)
            mod = addr_to_module(a_int, map_entries)
            if should_resolve_module(mod, main_module_hint):
                all_addrs.add(frame['addr'])

    print(f'\n  Addresses to resolve: {len(all_addrs)}')

    # ── Resolve ──
    addr_map = {}
    if args.no_resolve or not all_addrs:
        for a in all_addrs:
            addr_map[a] = {'func': '???', 'loc': '???'}
        print('  Skipping addr2line resolution')
    else:
        if a2l and binary and binary.is_file():
            print(f'  Using: {a2l}')
            print(f'  Binary: {binary}')
            addr_map = resolve_addresses(all_addrs, str(binary), pie_base, a2l)
            resolved = sum(1 for v in addr_map.values() if v['func'] not in ('??', '???'))
            print(f'  Resolved: {resolved}/{len(all_addrs)} addresses')
        else:
            if not a2l:
                print('  WARNING: No addr2line found in PATH. Addresses will not be resolved.')
            if not binary or not binary.is_file():
                print(f'  WARNING: Binary not found: {binary}')
            for a in all_addrs:
                addr_map[a] = {'func': '???', 'loc': '???'}

    # ── Generate HTML ──
    print('\n  Generating HTML report...')
    report_html = generate_html(snapshots, backtraces, addr_map, (pie_base, map_entries), raw_files, str(output))

    output.parent.mkdir(parents=True, exist_ok=True)
    with open(output, 'w', encoding='utf-8') as f:
        f.write(report_html)

    size_kb = output.stat().st_size / 1024
    print(f'  Written: {output} ({size_kb:.1f} KB)')
    print(f'\n  Done! Open in a browser:')
    print(f'    {output}')


if __name__ == '__main__':
    main()
