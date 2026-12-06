#!/usr/bin/env python3
"""Is a branch ready to open as a pull request on dev: the mechanical rules of peanuts/docs/CONTRIBUTING.md ("Before opening a pull request"), checked
before a reviewer has to send the PR back for them. Run it from a checkout of the branch:

    python3 peanuts/scripts/pr_ready.py

The base is the remote's dev (upstream/dev, else origin/dev, else dev); --base picks another, such as the head of the PR this one stacks on.
--body <file> (or - for stdin) checks a stacked PR's description for "Depends on: #<n>".
--impact prints only the non-blocking impact analysis for shared-code changes (always exits 0 unless git fails).

Must fix (exit 1):
  base        behind <base> and conflicting with it (behind without a conflict is a warning), carrying another branch's unmerged commits (a PR head)
              or stacked on another PR without "Depends on: #<n>" in the body, or merge commits
  binary      a binary file, or a .bin / .so / .apk / .dll / shader library / prewarm seed / pack added or changed; anything under dm/third_party/ but a .cs diff
  size        a file over about 10 MB or 200,000 rows that was under it at the merge-base (already over it there: a warning)
  owned       a hand edit to a generated or maintainer-owned file: the games table and the credits in README.md, peanuts/docs/README.github.md, the game
              catalog (peanuts/games.json, peanuts/games.tsv, peanuts_games.json), the release list, the version, .github/ISSUE_TEMPLATE/*, the shader chain
              lock and headers, a game added to nxGames or a profile's readiness.tsv (both put the game in the default APK)
  split       a new env switch or [auto] rule together with a game profile; an every-game change together with a game profile
  profile     a recommend row without a comment above it citing README.md or docs/reference, a build row with an empty or '?' display version,
              iOS-only or unknown game.tsv keys (pad_layout, pso_mtl4, pso_gpu, present_snap, enc_thread, zip_store .metallib), a 0-byte or headerless
              profile table, a missing game note (README.md), or a note whose Status says it plays while Open still lists device checks
  text        an em dash, en dash, middle dot or bullet added to code (in tests and data files: a warning); CRLF line endings added under dm/games/
  docs        dm/tools/docs_patches.py --check fails (docs/agents/game-patches.md out of date; run when <head> is the checkout's HEAD)
  publish     peanuts/scripts/check-publish.sh fails (run when <head> is the checkout's HEAD)
Warnings (exit 0): every-game scope (the title and body say so), size over about 1,000 lines, the same characters in data files, C logic without a test,
a runtime change without a docs entry, a shader_split.py change beside a profile, a commit author or committer not on a users.noreply.github.com address
(GitHub's web-flow committer, GitHub <noreply@github.com>, is fine). Then a list of what no script can check (device runs, drivers, gameplay), to say in
the PR.

Usage:  pr_ready.py [--base <ref>] [--body <file>] [--impact] [<head>]
Exit 0 when nothing must be fixed, 1 when something must, 2 on a usage or git error.
"""
import argparse
import re
import shutil
import subprocess
import sys

BINARY = re.compile(r'\.(bin|so|a|apk|aab|dll|dylib|exe|lib|nup|seed|metallib|spv|zip|jar|keys|nsp|xci|nca)$', re.I)
OWNED = re.compile(r'^(peanuts/docs/README\.github\.md|peanuts/games\.(json|tsv)|android/app/src/peanuts/res/raw/peanuts_games\.json|peanuts/release-titles\.txt|'
                   r'peanuts/VERSION|\.github/ISSUE_TEMPLATE/.*|dm/gfx/tools/dmsh_chain\.lock|dm/gfx/nvn/dmsh_chain(_vk)?\.h|dm/games/[0-9A-Fa-f]{16}/readiness\.tsv)$')
# host, hle_*, vka_*, the shader chain and translator, the rewriter (in every pack's rewrite key), the user's scripts, the launcher
EVERY_GAME = re.compile(r'^(dm/(host|gfx|peanuts|third_party)/|android/host/|dm/tools/patch_nso\.py$|scripts/|android/app/.*\.(java|kt|gradle|kts)$)')
SPLIT_READER = 'dm/gfx/tools/shader_split.py'   # a new reader keyed on its own file magic lands beside its profile (#368, #580): a warning
CAP_BYTES, CAP_ROWS = 10_000_000, 200_000
WEB_FLOW = 'GitHub <noreply@github.com>'   # the committer of every commit made in GitHub's web editor
TESTS = re.compile(r'(^|/)tests?/|(^|/)test_[^/]*\.py$|Test\.(java|kt)$|_test\.(c|cc|cpp)$')
PROFILE = re.compile(r'^dm/games/([0-9A-Fa-f]{16})/')
PROFILE_GAME_TSV = re.compile(r'^dm/games/[0-9A-Fa-f]{16}/game\.tsv$')
PROFILE_TABLE = re.compile(r'^dm/games/[0-9A-Fa-f]{16}/(?!game\.tsv$|readiness\.tsv$)[^/]+\.tsv$')
PROFILE_NOTE = re.compile(r'^dm/games/[0-9A-Fa-f]{16}/README\.md$')
NOTES = re.compile(r'^(docs/reference/[^/]+\.md|dm/games/[0-9A-Fa-f]{16}/README\.md)$')
RUNTIME = re.compile(EVERY_GAME.pattern + r'|^android/app/src/main/|^dm/games/[0-9A-Fa-f]{16}/')
CODE = re.compile(r'\.(c|h|cc|cpp|hpp|m|mm|java|kt|py|sh|cs|glsl|comp|js|ps1|bat|cmd|command|cmake|gradle)$|(^|/)CMakeLists\.txt$')
DOC = re.compile(r'\.(md|txt|html|rst)$|^wiki/|(^|/)LICEN[CS]E')
AUTO_RULES = 'dm/gfx/vk_android/vka_auto.h'
CHARS = {chr(0x2014): 'an em dash', chr(0x2013): 'an en dash', chr(0xB7): 'a middle dot', chr(0x2022): 'a bullet'}   # spelled out: this file stays clean
BIG = 1000
GENERATED_TABLE = re.compile(r'^dm/games/[^/]+/(?!game\.tsv$)[^/]+\.tsv$')   # shader tables the tools write: not counted in the size
DEPENDS_ON = re.compile(r'(?i)\bdepends\s+on\s*:\s*#\d+')
# iOS/Mac-only game.tsv keys unused on Android (CONTRIBUTING.md, "The profile")
IOS_ONLY_KEYS = {'pad_layout', 'pso_mtl4', 'pso_gpu', 'present_snap', 'enc_thread'}
# fallback keys for synthetic repos without dm/games/README.md or dm/games/game.py; live runs also read both at <head>
KNOWN_GAME_KEYS = {
    'alloc_big_align', 'android_builds', 'android_window', 'app_category', 'app_pool', 'aspect', 'aspect_plan', 'aspect_plan_untested',
    'av1_decoder', 'avc_low_latency', 'build', 'capture_keys', 'cheats', 'core_preempt', 'depth_mode', 'device_api', 'devtools',
    'dlss_standin', 'draw_barriers', 'drs_ctl', 'event_wait', 'fastboot_env', 'fps_decouple', 'fps_hold', 'fps_limit', 'fps_limit_max',
    'fps_limit_min', 'fps_limit_present', 'fps_memory', 'fps_modes', 'fps_owned_default', 'fps_plan', 'fps_plan_120', 'fps_step_elapsed',
    'fps_steps', 'fps_target', 'fpslocker', 'fpslocker_plan', 'game_args', 'game_env', 'gpu_timestamps', 'graphics_scale', 'ipa',
    'link_play', 'low_ram_app_pool_mb', 'low_ram_img_cache_max_mb', 'low_ram_place_part_mb', 'mem_alias', 'mem_map_limit', 'mem_reserve',
    'mem_stack', 'mem_used', 'mesh_prepass_cut', 'mesh_vegetation_cut', 'modules', 'name', 'nro_build', 'occlusion_split_pass', 'op_mode',
    'option', 'option_group', 'option_patch', 'package', 'perf_mode', 'place_join_mb', 'present_interval', 'program_id',
    'push_desc_qcom_old', 'recommend', 'render_base', 'render_cfg', 'render_cond', 'render_quality', 'res_levels', 'res_preset',
    'res_preset_from', 'romfs_check', 'romfs_marker', 'romfs_substitute', 'rt_pool', 'sb_gw', 'scene_arg', 'scene_output', 'scene_scale',
    'scene_scale_palette', 'shader_groups', 'shader_key_skip', 'shader_note', 'shader_versions', 'shared_font', 'skip_layers',
    'stdalloc_cap', 'subgroup_one_lane', 'sys_resource', 'tex_dirty_upload', 'tex_dyn_slots', 'tex_flush_upload', 'tex_pool_range',
    'tex_soft', 'thermal_cap', 'time_of_day', 'title_id', 'ue_fps_cvar', 'ue_texture_pool', 'variant', 'variant_romfs', 'vconv_range',
    'window_fn', 'zip_store',
}
NOTE_NEG_PLAY = re.compile(r"\b(not\s+(yet\s+)?(playable|played|running|run|tested)|does\s+not\s+play|doesn't\s+play|cannot\s+play|can't\s+play|never\s+played)\b", re.I)
NOTE_PLAYS = re.compile(r'\b(plays|playable|runs\s+on|reaches\s+(gameplay|play)|into\s+play)\b', re.I)
NOTE_OPEN_DEVICE = re.compile(
    r'\b(not\s+(yet\s+)?(run|tested|checked|verified)\s+on\s+(a\s+)?(device|hardware)'
    r'|untested\s+on\s+(a\s+)?(device|hardware)'
    r'|no\s+(device|hardware)\s+(run|test|check|testing|verification)s?'
    r'|(device|hardware)\s+(check|test|run|testing|verification)s?\s+(are\s+|is\s+)?(still\s+)?(to\s+do|pending|remaining|needed|required|open|not\s+(yet\s+)?done)'
    r'|(needs?|pending|awaiting|requires?)\s+(a\s+)?(device|hardware)\s+(run|test|check|testing|verification)s?)\b',
    re.I,
)
# Shared-code subsystem matchers for non-blocking impact analysis: (path pattern, area label, profile predicate on (keys, text_lower))
IMPACT_RULES = [
    (re.compile(r'(uepak|ue_cvar|ue_region|hle_uemalloc|hle_uecvar)'), 'Unreal Engine games',
     lambda k, t: 'unreal' in t or '.pak' in t or 'ue_fps_cvar' in k or 'ue_texture_pool' in k),
    (re.compile(r'unityfs'), 'Unity games',
     lambda k, t: 'unity' in t or '.assets' in t or '.bundle' in t),
    (re.compile(r'(hle_movie|movie_avc|hle_codec|hle_audio)'), 'games with video/audio playback',
     lambda k, t: bool(k & {'avc_low_latency', 'av1_decoder'}) or any(w in t for w in ('movie', '.mp4', '.webm', '.usm'))),
    (re.compile(r'(hle_fpslock|fpslocker)'), 'games with frame-rate controls',
     lambda k, t: bool(k & {'fps_limit', 'fps_target', 'fps_modes', 'fpslocker', 'fps_plan', 'fps_memory', 'fps_decouple', 'fps_steps'})),
    (re.compile(r'(dm/gfx/gl/|hle_gl|egl)'), 'OpenGL / EGL games',
     lambda k, t: 'opengl' in t or 'glsl' in t),
    (re.compile(r'dm/gfx/vk/'), 'Vulkan guest-layer games',
     lambda k, t: 'vulkan' in t or 'no nvn' in t),
    (re.compile(r'hle_cheats'), 'games with cheats', lambda k, t: 'cheats' in k),
    (re.compile(r'hle_render'), 'games with render_cfg', lambda k, t: 'render_cfg' in k),
    (re.compile(r'aspect_plan'), 'games with aspect_plan', lambda k, t: 'aspect_plan' in k),
    (re.compile(r'vka_soft'), 'games with soft textures', lambda k, t: 'tex_soft' in k),
    (re.compile(r'vka_tbuf'), 'games with storage-buffer texel sync', lambda k, t: 'sb_gw' in k),
    (re.compile(r'vka_lowram'), 'games with low-RAM keys',
     lambda k, t: bool(k & {'low_ram_place_part_mb', 'low_ram_img_cache_max_mb', 'low_ram_app_pool_mb'})),
    (re.compile(r'vka_dlss'), 'games with DLSS stand-in', lambda k, t: 'dlss_standin' in k),
    (re.compile(r'dm/peanuts/import'), 'every game import (base + update)', lambda k, t: t.count('\nbuild\t') >= 2),
    (re.compile(r'(shader_split|dmsh_|vk_android_|dm/third_party/)'), 'every NVN game shader split/translation',
     lambda k, t: 'no nvn' not in t),
    (re.compile(r'(dm/gfx/vk_android/|dm/gfx/nvn/)'), 'every NVN game on the Vulkan replay',
     lambda k, t: 'no nvn' not in t),
]
REMINDERS = [
    'device run on the current release runtime with a pack prepared from the current chain: Turnip 27.0.0-R2 (never R3) and the Qualcomm system driver;'
    ' say which did not run',
    'real gameplay past the level load (a new game: player control), fps from SurfaceFlinger, memory at the heavy spot',
    'device, chip, RAM, Android version, driver versions and the build ID from the log',
    'the Python suite compared with its merge-base (no new failures), host tests for changed C (dm/host/tests), JVM tests if Java changed',
    'generated docs current: env_switches.py --check, docs_symptoms.py --check, check-profiles.sh',
    'a chain or translator change: the shader impact report (vk_delta.tsv entries changed, by stage) and spirv-val on every module',
    'profile tables exactly as the tools wrote them, memory rows measured',
    'the body follows the PR template, says what was not checked, and every claim matches the code',
]


def git(*a, stdin=None):
    """git's output as text, line endings kept (a CRLF line must stay visible)"""
    r = subprocess.run(['git', *a], capture_output=True, input=stdin and stdin.encode())
    if r.returncode: raise RuntimeError(r.stderr.decode('utf-8', 'replace').strip() or f'git {a[0]} failed')
    return r.stdout.decode('utf-8', 'replace')


def blob_exists(rev, p):
    return subprocess.run(['git', 'cat-file', '-e', f'{rev}:{p}'], capture_output=True).returncode == 0


def find_dev():
    for ref in ('upstream/dev', 'origin/dev', 'dev'):
        if subprocess.run(['git', 'rev-parse', '-q', '--verify', f'{ref}^{{commit}}'], capture_output=True).returncode == 0: return ref
    return None


def default_base():
    ref = find_dev()
    if ref: return ref
    raise RuntimeError('no upstream/dev, origin/dev or dev: fetch dev, or name the base with --base')


def is_dev_line(ref):
    return re.search(r'(^|/)dev(-\d[^/]*)?$', ref) is not None


def parse(diff):
    """{path: ([(new start, new count)], [(new line, added text)], [removed text])} of a -U0 diff"""
    out, cur, n = {}, None, 0
    for l in diff.split('\n'):   # not splitlines(): a CR stays on its line
        if l.startswith('diff --git '):
            m = re.match(r'diff --git a/(.*) b/(.*)$', l)
            cur = m.group(2) if m else None
            if cur: out[cur] = ([], [], [])
        elif cur is None or l.startswith(('+++ ', '--- ')): continue
        elif l.startswith('@@'):
            m = re.match(r'@@ -\S+ \+(\d+)(?:,(\d+))?', l)
            n = int(m.group(1)); out[cur][0].append((n, int(m.group(2) or 1)))
        elif l.startswith('+'): out[cur][1].append((n, l[1:])); n += 1
        elif l.startswith('-'): out[cur][2].append(l[1:])
    return out


def readme_regions(text):
    """[(first, last)] line ranges of README.md the maintainer's tools own: the games table and the credits"""
    lines, regions, b = text.splitlines(), [], None
    for i, l in enumerate(lines, 1):
        if 'TABLE_BEGIN' in l: b = i
        elif 'TABLE_END' in l and b: regions.append((b, i)); b = None
    for i, l in enumerate(lines, 1):
        if l.startswith('## ') and 'Credits' in l:
            end = next((j - 1 for j in range(i + 1, len(lines) + 1) if lines[j - 1].startswith('## ')), len(lines))
            regions.append((i, end))
    return regions


def base_findings(base, head, body=None):
    fix, warn, mb, tip = [], [], git('merge-base', base, head).strip(), git('rev-parse', base).strip()
    if mb != tip:
        behind = f'{git("rev-list", "--count", f"{head}..{base}").strip()} commits behind {base} (merge-base {mb[:8]})'
        if subprocess.run(['git', 'merge-tree', '--write-tree', '--quiet', base, head], capture_output=True).returncode:
            fix.append(('base', f'{behind} and it conflicts with {base}: rebase onto {base}'))
        else: warn.append(('base', f'{behind}, no conflict: rebase onto {base} before opening'))
    head_c = git('rev-parse', head).strip()
    stacked = {}
    for l in git('for-each-ref', '--merged', head, '--no-merged', base, '--format=%(objectname) %(refname:short)', 'refs/heads', 'refs/remotes', 'refs/pull').splitlines():
        sha, name = l.split(' ', 1)
        if sha != head_c and not is_dev_line(name): stacked.setdefault(sha, []).append(name)   # the dev line is the base, not another PR
    has_dep = body is not None and DEPENDS_ON.search(body) is not None
    for sha, names in stacked.items():
        if has_dep:
            warn.append(('base', f'stacked on {", ".join(names)} ({sha[:8]}, not in {base}); PR body declares Depends on: #, keep draft until it lands and check with --base {names[-1]}'))
        elif body is not None:
            fix.append(('base', f'built on {", ".join(names)} ({sha[:8]}, not in {base}) without "Depends on: #<n>" in the PR body: base it on {base}, or declare "Depends on: #<n>" and check with --base {names[-1]}'))
        else:
            fix.append(('base', f'built on {", ".join(names)} ({sha[:8]}, not in {base}): base it on {base}, or stack it on that PR, write "Depends on: #<n>" in the PR body, and check with --base {names[-1]}'))
    if not stacked and not is_dev_line(base):
        dev = find_dev()
        if dev and git('rev-list', '--count', f'{dev}..{base}').strip() != '0':
            if body is not None and not has_dep:
                fix.append(('base', f'stacked on {base} (not in {dev}) without "Depends on: #<n>" in the PR body'))
            elif body is None:
                warn.append(('base', f'stacked on {base} (not in {dev}): write "Depends on: #<n>" in the PR body (pass --body <file> to check it)'))
    merges = git('rev-list', '--merges', f'{base}..{head}').split()
    if merges: fix.append(('base', f'{len(merges)} merge commit(s) ({", ".join(m[:8] for m in merges[:3])}): rebase, do not merge'))
    return fix, warn, mb


def known_game_keys(rev):
    """game.tsv keys read by the tools at <rev>, starting from KNOWN_GAME_KEYS plus any added in dm/games/README.md or game.py"""
    keys = set(KNOWN_GAME_KEYS)
    if blob_exists(rev, 'dm/games/README.md'):
        text = git('show', f'{rev}:dm/games/README.md')
        if '## Keys' in text:
            sec = text.split('## Keys', 1)[1].split('\n### ', 1)[0]
            for l in sec.splitlines():
                if l.startswith('| `'):
                    keys.update(re.findall(r'`([a-z][a-z0-9_]+)\b', l.split('|')[1]))
    if blob_exists(rev, 'dm/games/game.py'):
        src = git('show', f'{rev}:dm/games/game.py')
        keys.update(re.findall(r"""g\.(?:get|values|words|int|pairs)\(\s*['"]([a-z][a-z0-9_]+)['"]""", src))
    return keys


def note_section(text, heading):
    m = re.search(rf'(?ims)^##\s+{re.escape(heading)}\b[^\n]*\n(.*?)(?=^##\s|\Z)', text)
    return m.group(1).strip() if m else ''


def profile_findings(head, paths, files, profiles):
    """profile checks on touched dm/games/<id>/ files: recommend citations, display versions, keys, tables, notes"""
    fix, missing_notes = [], set()
    known = known_game_keys(head) if any(PROFILE_GAME_TSV.match(p) for p in paths) else KNOWN_GAME_KEYS
    for gid in profiles:
        note_path = f'dm/games/{gid}/README.md'
        if not blob_exists(head, note_path):
            missing_notes.add(gid)
            fix.append(('profile', f'{note_path}: missing game note (Status, Tested on, Builds, Open)'))
    for p in paths:
        if PROFILE_NOTE.match(p):
            text = git('show', f'{head}:{p}')
            st, op = note_section(text, 'Status'), note_section(text, 'Open')
            if st and op and NOTE_PLAYS.search(NOTE_NEG_PLAY.sub('', st)) and NOTE_OPEN_DEVICE.search(op):
                fix.append(('profile', f'{p}: Status says the game plays while Open still lists device checks; update Open to match what was run'))
        elif PROFILE_TABLE.match(p):
            raw = subprocess.run(['git', 'cat-file', 'blob', f'{head}:{p}'], capture_output=True).stdout
            if not raw.strip():
                fix.append(('profile', f'{p}: empty (0-byte) table; regenerate it with the tool that writes it'))
            elif not raw.startswith(b'#'):
                fix.append(('profile', f'{p}: table has no "#" header line; keep the header written by the tool'))
        elif PROFILE_GAME_TSV.match(p):
            full = git('show', f'{head}:{p}').splitlines()
            for i, l in enumerate(full):
                if l.startswith('recommend\t'):
                    above = full[i - 1] if i else ''
                    j = i - 1
                    while j >= 0 and full[j].startswith('#'): j -= 1
                    block = ' '.join(full[j + 1:i])
                    if not (above.startswith('#') and ('README.md' in block or 'docs/reference' in block)):
                        fix.append(('profile', f'{p}:{i + 1}: recommend row without a comment above it citing README.md or docs/reference (test_android_recommend)'))
            for n, t in files[p][1]:
                s = t.rstrip('\r')
                if not s.strip() or s.lstrip().startswith('#'): continue
                cols = s.split('\t')
                k = cols[0].strip()
                if k in IOS_ONLY_KEYS:
                    fix.append(('profile', f'{p}:{n}: {k} is iOS/Mac-only and unused on Android; drop it'))
                elif k == 'zip_store' and any('.metallib' in c.lower() for c in cols[1:]):
                    fix.append(('profile', f'{p}:{n}: zip_store lists .metallib (iOS Metal library, unused on Android); drop .metallib'))
                elif k not in known:
                    fix.append(('profile', f'{p}:{n}: unknown game.tsv key {k!r} (nothing reads it)'))
                if k == 'build':
                    disp = cols[2].strip() if len(cols) >= 3 else ''
                    if not disp or disp == '?' or '=' in disp:
                        fix.append(('profile', f'{p}:{n}: build row has no display version (fill column 3 with the game\'s display version, e.g. 1.0.0)'))
    return fix, missing_notes


def diff_findings(base, head):
    fix, warn = [], []
    status = dict(reversed(l.split('\t', 1)) for l in git('diff', '--no-renames', '--name-status', f'{base}...{head}').splitlines())
    size = 0
    for l in git('diff', '--no-renames', '--numstat', f'{base}...{head}').splitlines():
        a, d, p = l.split('\t', 2)
        if status.get(p) == 'D': continue
        if a == '-' or BINARY.search(p): fix.append(('binary', f'{p}: a binary or built file; the maintainer builds every binary from source'))
        elif not GENERATED_TABLE.match(p): size += int(a) + int(d)
        if p.startswith('dm/third_party/') and (status.get(p) == 'A' or not p.endswith('.cs')):
            fix.append(('binary', f'{p}: nothing under dm/third_party/ but a marked .cs diff (vendored code changes as a version bump)'))
    files = parse(git('diff', '-U0', '--no-renames', '--no-color', '--no-ext-diff', f'{base}...{head}'))
    paths = [p for p in files if status.get(p) != 'D']

    mb = git('merge-base', base, head).strip()
    for p in paths:
        big, was = over_cap(head, p), over_cap(mb, p)
        if big: (warn if was else fix).append(('size', f'{p}: {big}' + (', as it was at the merge-base' if was else
                                                                    f': keep a file under about {CAP_BYTES // 10**6} MB and {CAP_ROWS:,} rows')))
        if p.startswith('dm/games/') and any(t.endswith('\r') for _, t in files[p][1]):
            fix.append(('text', f'{p}: CRLF line endings; the profile tools and check-profiles.sh read LF only'))

    for p in paths:
        if OWNED.match(p): fix.append(('owned', f'{p}: generated or maintainer-owned, leave it to the maintainer\'s tools'))
    if 'README.md' in paths:
        regions = readme_regions(git('show', f'{head}:README.md'))
        for s, c in files['README.md'][0]:
            if any(s <= e and s + max(c, 1) - 1 >= b for b, e in regions):
                fix.append(('owned', f'README.md:{s}: the games table and the credits are written by peanuts/scripts/games_catalog.py and the maintainer')); break
    if any(t.startswith('nxGames=') for _, t in files.get('android/app/gradle.properties', ([], [], []))[1]):
        fix.append(('owned', 'android/app/gradle.properties: nxGames changed; a game joins the default APK when the maintainer ships it'))

    every = [p for p in paths if EVERY_GAME.match(p) and not TESTS.search(p) and p != SPLIT_READER]
    profiles = sorted({PROFILE.match(p).group(1) for p in paths if PROFILE.match(p)})
    pfix, missing_notes = profile_findings(head, paths, files, profiles)
    fix += pfix
    if SPLIT_READER in paths and profiles:
        warn.append(('split', f'{SPLIT_READER} with the profile of {", ".join(profiles)}: fine beside it when the new reader runs only on its own file'
                              ' magic; a change to other games\' splits is its own PR first'))
    old = {t.split('\t', 1)[0] for t in files.get('docs/env_switches.tsv', ([], [], []))[2]}
    switches = [t.split('\t', 1)[0] for _, t in files.get('docs/env_switches.tsv', ([], [], []))[1] if t.split('\t', 1)[0] not in old]
    if AUTO_RULES in paths: switches.append('[auto] rules in ' + AUTO_RULES)
    if switches and profiles:
        fix.append(('split', f'new switch {", ".join(switches)} with the profile of {", ".join(profiles)}: the switch is its own PR (off by default, its docs rows'
                             ' and tests); the profile that sets it stacks on it'))
    if every and profiles:
        fix.append(('split', f'every-game code ({", ".join(every[:3])}{", ..." if len(every) > 3 else ""}) with the profile of {", ".join(profiles)}: the every-game'
                             ' change goes in its own PR first, the profile stacks on it'))
    if every:
        warn.append(('scope', f'touches every game ({", ".join(every[:5])}{", ..." if len(every) > 5 else ""}): the title and the body say so and list the release'
                              ' games it touches, and it is its own PR'))
    if size > BIG: warn.append(('size', f'about {size} lines changed (shader tables not counted): over about {BIG}, open an issue first or split'))

    for p in paths:
        if DOC.search(p) or BINARY.search(p) or GENERATED_TABLE.match(p): continue
        kind = 'test' if TESTS.search(p) else 'code' if CODE.search(p) else 'data'   # a test may quote the character it rejects
        for n, t in files[p][1]:
            bad = [w for ch, w in CHARS.items() if ch in t]
            if bad: (fix if kind == 'code' else warn).append(('text', f'{p}:{n}: {", ".join(bad)} in {kind}: {t.strip()[:120]}'))

    logic = [p for p in paths if p.endswith(('.c', '.h')) and not TESTS.search(p)
             and any(t.strip() and not t.strip().startswith(('//', '/*', '*')) for _, t in files[p][1])]
    if logic and not any(TESTS.search(p) for p in paths):
        warn.append(('test', f'C logic changed ({", ".join(logic[:3])}) and no test touched: new logic needs a new test (dm/host/tests, dm/gfx/tests)'))
    rt_paths = [p for p in paths if RUNTIME.match(p)]
    only_missing_profile_notes = profiles and rt_paths and all(PROFILE.match(p) for p in rt_paths) and all(gid in missing_notes for gid in profiles)
    if rt_paths and not any(NOTES.match(p) for p in paths) and not only_missing_profile_notes:
        warn.append(('docs', 'docs entry missing: the game note (dm/games/<id>/README.md) or a docs/reference/*.md entry (Symptom, Cause, Fix, Found on),'
                             ' then dm/tools/docs_symptoms.py'))
    return fix, warn, len(paths)


def over_cap(rev, p):
    """'<n> bytes' or '<n> rows' when <rev>:<p> is over the cap, else ''"""
    info = git('cat-file', '--batch-check', stdin=f'{rev}:{p}\n').split()
    if len(info) < 3 or info[1] != 'blob': return ''   # not at <rev>
    n = int(info[2])
    if n > CAP_BYTES: return f'{n:,} bytes'
    if n > CAP_ROWS:   # 200,000 rows take at least that many bytes
        rows = subprocess.run(['git', 'cat-file', 'blob', f'{rev}:{p}'], capture_output=True).stdout.count(b'\n')
        if rows > CAP_ROWS: return f'{rows:,} rows'
    return ''


def author_findings(base, head):
    """warnings: an address that is not GitHub's noreply one puts a personal e-mail in the public history"""
    bad = {}
    for l in git('log', '--format=%h\t%an <%ae>\t%cn <%ce>', f'{base}..{head}').splitlines():
        h, a, c = l.split('\t')
        for who, v in (('author', a), ('committer', c)):
            if not v.rstrip('>').endswith('@users.noreply.github.com') and not (who == 'committer' and v == WEB_FLOW):
                bad.setdefault(f'{who} {v}', []).append(h)
    return [('author', f'{k} on {len(hs)} commit(s) ({", ".join(hs[:4])}{", ..." if len(hs) > 4 else ""}): use your GitHub noreply address'
                       ' (git config user.email, then git rebase --exec "git commit --amend --no-edit --reset-author")') for k, hs in bad.items()]


def script_findings(base, head, mb):
    """the repository's own gates, run on the checkout when <head> is its HEAD"""
    fix, warn = [], []
    top = git('rev-parse', '--show-toplevel').strip()
    runs = [
        ('publish', 'sh', 'peanuts/scripts/check-publish.sh', [mb]),
        ('docs', sys.executable, 'dm/tools/docs_patches.py', ['--check']),
    ]
    runs = [r for r in runs if blob_exists(head, r[2])]
    if not runs: return fix, warn
    checked_out = git('rev-parse', head).strip() == git('rev-parse', 'HEAD').strip()
    if not checked_out:
        warn.append(('publish', f'not run: {", ".join(r[2] for r in runs)} (check out {head} and run this again)')); return fix, warn
    skipped_sh = []
    for kind, runner, s, a in runs:
        if runner == 'sh' and not shutil.which('sh'):
            skipped_sh.append(s); continue
        r = subprocess.run([runner, s, *a], cwd=top, capture_output=True, text=True, encoding='utf-8', errors='replace')
        if r.returncode:
            out = (r.stdout + r.stderr).strip().splitlines()
            fix.append((kind, f'{s} {" ".join(a)} failed:\n' + '\n'.join('        ' + l[:200] for l in out[-12:])))
    if skipped_sh:
        warn.append(('publish', f'not run (no sh): {", ".join(skipped_sh)}'))
    return fix, warn


def load_profiles(rev):
    """[(tid, name, keys, text_lower, is_release)] of every dm/games/<id>/game.tsv at <rev>, release titles first"""
    rel = []
    if blob_exists(rev, 'peanuts/release-titles.txt'):
        rel = [l.strip() for l in git('show', f'{rev}:peanuts/release-titles.txt').splitlines() if l.strip() and not l.startswith('#')]
    rank = {tid: i for i, tid in enumerate(rel)}
    if not blob_exists(rev, 'dm/games'): return []
    names = git('ls-tree', '--name-only', rev, 'dm/games/').splitlines()
    tids = sorted(p.split('/')[-1] for p in names if re.fullmatch(r'dm/games/[0-9A-Fa-f]{16}', p))
    if not tids: return []
    req = ''.join(f'{rev}:dm/games/{t}/game.tsv\n' for t in tids).encode()
    raw = subprocess.run(['git', 'cat-file', '--batch'], input=req, capture_output=True).stdout
    out, pos = [], 0
    for tid in tids:
        nl = raw.find(b'\n', pos)
        if nl < 0: break
        hdr = raw[pos:nl].decode('utf-8', 'replace').split()
        pos = nl + 1
        if len(hdr) < 3 or hdr[1] != 'blob': continue
        sz = int(hdr[2])
        text = raw[pos:pos + sz].decode('utf-8', 'replace')
        pos += sz + 1
        keys, gname = set(), tid
        for l in text.splitlines():
            if not l.strip() or l.lstrip().startswith('#'): continue
            cols = l.split('\t')
            k = cols[0].strip()
            keys.add(k)
            if k == 'name' and len(cols) > 1 and cols[1].strip(): gname = cols[1].strip()
        out.append((tid, gname, keys, '\n' + text.lower(), tid in rank, rank.get(tid, 10**9)))
    out.sort(key=lambda r: (r[5], r[0]))
    return [(tid, gname, keys, text_l, is_rel) for tid, gname, keys, text_l, is_rel, _ in out]


def impact_analysis(base, head):
    """Non-blocking impact summary for shared-code changes, suggesting 1 game to regression-check before opening."""
    status = dict(reversed(l.split('\t', 1)) for l in git('diff', '--no-renames', '--name-status', f'{base}...{head}').splitlines())
    paths = [p for p, st in status.items() if st != 'D']
    shared = sorted(p for p in paths if EVERY_GAME.match(p) and not TESTS.search(p))
    if not shared: return []
    own = {PROFILE.match(p).group(1) for p in paths if PROFILE.match(p)}
    all_profs = load_profiles(head)
    areas, affected, narrowest = [], {}, None
    for p in shared:
        rule = next((r for r in IMPACT_RULES if r[0].search(p)), None)
        label = rule[1] if rule else 'every game'
        if label not in areas: areas.append(label)
        if all_profs:
            matched = [pr for pr in all_profs if rule[2](pr[2], pr[3])] if rule else list(all_profs)
            if not matched: matched = list(all_profs)
            for pr in matched: affected[pr[0]] = pr
            if narrowest is None or len(matched) < len(narrowest): narrowest = matched
    lines = [f'touched shared code ({len(shared)} file(s)): {", ".join(shared[:5])}{", ..." if len(shared) > 5 else ""} ({"; ".join(areas)})']
    if all_profs:
        rel_n = sum(1 for pr in affected.values() if pr[4])
        src_n = len(affected) - rel_n
        lines.append(f'affected profiles: {rel_n} release, {src_n} source-built ({len(affected)} total)')
        pool = narrowest or list(affected.values())
        cand = (next((pr for pr in pool if pr[4] and pr[0] not in own), None)
                or next((pr for pr in pool if pr[0] not in own), None)
                or next((pr for pr in pool if pr[4]), None)
                or pool[0])
        lines.append(f'suggested regression check (1 game): {cand[1]} ({cand[0]})')
    else:
        lines.append('suggested regression check (1 game): pick 1 unaffected release game that exercises the changed path')
    lines.append('follow your changes through that game (or another affected release game you have on hand) and post the regression findings in the PR'
                 ' (code path exercised, what you ran, and whether anything changed)')
    return lines


def report(base, head, mb, nfiles, fix, warn, impact):
    lines = [f'pr_ready: {head} against {base} (merge-base {mb[:8]}, {git("rev-list", "--count", f"{base}..{head}").strip()} commits, {nfiles} files)']
    for title, fs in ((f'must fix ({len(fix)}):', fix), (f'warnings ({len(warn)}):', warn)):
        if fs: lines.append(title); lines += [f'  {k}: {t}' for k, t in fs]
    if not fix: lines.append('nothing to fix that a script can see')
    if impact:
        lines.append('impact analysis (non-blocking):')
        lines += ['  ' + l for l in impact]
    lines.append('not checked by a script (say each in the PR):')
    lines += ['  - ' + r for r in REMINDERS]
    return '\n'.join(lines)


def main(argv):
    ap = argparse.ArgumentParser(prog='pr_ready.py', description='the mechanical rules a pull request is sent back for')
    ap.add_argument('--base', help='the branch the PR targets (default: upstream/dev, else origin/dev, else dev)')
    ap.add_argument('--body', help='PR description file (or - for stdin), checked for "Depends on: #<n>" when the branch is stacked')
    ap.add_argument('--impact', action='store_true', help='run only the non-blocking impact analysis for shared-code changes (always exits 0)')
    ap.add_argument('head', nargs='?', default='HEAD')
    try: args = ap.parse_args(argv[1:])
    except SystemExit as e: return 2 if e.code else 0
    head = args.head
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')   # the findings quote the characters they flag
    try:
        base = args.base or default_base()
        if args.impact:
            impact = impact_analysis(base, head)
            if impact:
                print('impact analysis (non-blocking):')
                for l in impact: print('  ' + l)
            else:
                print(f'impact analysis: no shared code touched ({head} against {base})')
            return 0
        body = None
        if args.body is not None:
            if args.body == '-': body = sys.stdin.read()
            else:
                try:
                    with open(args.body, encoding='utf-8', errors='replace') as f: body = f.read()
                except OSError as e: raise RuntimeError(f'cannot read --body {args.body}: {e}') from None
        fix, w1, mb = base_findings(base, head, body)
        f2, warn, nfiles = diff_findings(base, head)
        w3 = author_findings(base, head)
        f4, w4 = script_findings(base, head, mb)
        impact = impact_analysis(base, head)
        fix += f2 + f4; warn = w1 + warn + w3 + w4
    except RuntimeError as e:
        print(f'pr_ready: {e}', file=sys.stderr); return 2
    print(report(base, head, mb, nfiles, fix, warn, impact))
    return 1 if fix else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
