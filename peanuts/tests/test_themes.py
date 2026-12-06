"""Themes (Settings › App › Look › Theme, dev.peanuts.ui.Themes): every one of Banana's bn_* colours is a theme colour list in the Peanuts overlay,
every theme sets every colour, Classic stays equal to upstream's two sets, text stays readable on every theme, and BananaBackgroundView keeps its
three Backdrop lines."""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
APP = REPO / 'android/app/src'
MAIN_RES = APP / 'main/res'
RES = APP / 'peanuts/res'
THEMES_XML = RES / 'values/peanuts_themes.xml'
THEMES_JAVA = APP / 'main/java/dev/peanuts/ui/Themes.java'
BACKGROUND = APP / 'main/java/dev/nxnative/android/BananaBackgroundView.java'
COLOR = re.compile(r'<color name="(bn_[a-z0-9_]+)">(#[0-9A-Fa-f]{8})</color>')


def upstream(night=False):
    return dict(COLOR.findall((MAIN_RES / ('values-night' if night else 'values') / 'colors.xml').read_text(encoding='utf-8')))


def attr_of(name):
    return 'pn' + ''.join(p.capitalize() for p in name[3:].split('_'))


def styles():
    text = THEMES_XML.read_text(encoding='utf-8')
    out = {}
    for name, body in re.findall(r'<style name="PeanutsColors\.([A-Za-z]+)" parent="">(.*?)</style>', text, re.S):
        out[name] = dict(re.findall(r'<item name="(pn[A-Za-z0-9]+)">([^<]+)</item>', body))
    return out


def classic(night):
    text = (RES / ('values-night' if night else 'values') / 'peanuts_classic_colors.xml').read_text(encoding='utf-8')
    return dict(re.findall(r'<color name="pn_classic_([a-z0-9_]+)">(#[0-9A-Fa-f]{8})</color>', text))


def lum(argb):
    r, g, b = (int(argb[i:i + 2], 16) / 255 for i in (3, 5, 7))
    f = lambda c: c / 12.92 if c <= 0.03928 else ((c + 0.055) / 1.055) ** 2.4
    return 0.2126 * f(r) + 0.7152 * f(g) + 0.0722 * f(b)


def contrast(a, b):
    la, lb = sorted((lum(a), lum(b)), reverse=True)
    return (la + 0.05) / (lb + 0.05)


class ThemeColours(unittest.TestCase):
    def test_every_bn_colour_is_a_theme_colour_list_day_and_night(self):
        names = upstream().keys()
        self.assertEqual(len(names), 15)
        for q in ('color', 'color-night'):
            for n in names:
                f = RES / q / (n + '.xml')
                self.assertTrue(f.is_file(), f)
                self.assertIn('?attr/%s"' % attr_of(n), f.read_text(encoding='utf-8'), f)

    def test_every_theme_sets_every_colour(self):
        attrs = {attr_of(n) for n in upstream()}
        declared = set(re.findall(r'<attr name="(pn[A-Za-z0-9]+)" format="color" />', THEMES_XML.read_text(encoding='utf-8')))
        self.assertEqual(declared, attrs)
        s = styles()
        self.assertEqual(sorted(s), sorted(['Classic', 'Black', 'Aurora', 'Contours', 'Horizon', 'Paper', 'Monochrome', 'Frost', 'Iridescent', 'GameArt', 'Winter']))
        for name, items in s.items():
            self.assertEqual(set(items), attrs, name)

    def test_classic_is_upstream(self):
        """The drift check: Classic's copies are upstream's bn_* values, day and night (re-copy them when upstream changes a colour)"""
        for night in (False, True):
            up = upstream(night)
            self.assertEqual({'bn_' + k: v for k, v in classic(night).items()}, up, 'night' if night else 'day')
        for k, v in styles()['Classic'].items():
            self.assertTrue(v.startswith('@color/pn_classic_'), k)

    def test_theme_banana_is_upstreams_plus_classic(self):
        """The overlay's Theme.Banana (so the window Android draws before the app runs resolves the colour lists) is upstream's item for item"""
        item = re.compile(r'<item name="([^"]+)">([^<]+)</item>')
        style = re.compile(r'<style name="Theme\.Banana" parent="([^"]+)">(.*?)</style>', re.S)
        for q in ('', '-night'):
            up = style.search((MAIN_RES / ('values%s/themes.xml' % q)).read_text(encoding='utf-8'))
            ours = style.search((RES / ('values%s/peanuts_theme_banana.xml' % q)).read_text(encoding='utf-8'))
            self.assertEqual(ours.group(1), up.group(1), q)
            mine = dict(item.findall(ours.group(2)))
            self.assertEqual({k: v for k, v in mine.items() if not k.startswith('pn')}, dict(item.findall(up.group(2))), q)
            self.assertEqual({k: v for k, v in mine.items() if k.startswith('pn')}, {attr_of(n): '@color/pn_classic_' + n[3:] for n in upstream()}, q)

    def test_java_knows_every_theme_and_its_mark(self):
        java = THEMES_JAVA.read_text(encoding='utf-8')
        keys = re.findall(r'(\w+) = "([a-z]+)"', java.split('ALL')[0])
        names = {'classic': 'Classic', 'black': 'Black', 'aurora': 'Aurora', 'contours': 'Contours', 'horizon': 'Horizon', 'paper': 'Paper',
                 'mono': 'Monochrome', 'frost': 'Liquid frost', 'iridescent': 'Iridescent', 'gameart': 'Game art', 'custom': 'Custom', 'winter': 'Winter'}
        self.assertEqual(sorted(v for _, v in keys), sorted(names))
        for k, n in names.items():
            self.assertIn('return "%s";' % n, java) if k != 'classic' else None
            if k != 'classic':
                self.assertTrue((RES / 'drawable' / ('pn_icon_%s.xml' % k)).is_file(), k)


class Readable(unittest.TestCase):
    """Text 4.5 : 1 on the ground and on cards, the button's text on the button, the focus 3 : 1, the ready and danger marks 3 : 1"""

    def check(self, name, c):
        need = [('text', 'bg', 4.5), ('text_2', 'bg', 4.5), ('text', 'card', 4.5), ('text_2', 'card', 4.5), ('on_banana', 'banana', 4.5),
                ('text', 'tint', 4.5), ('accent', 'bg', 3), ('accent', 'card', 3), ('leaf', 'card', 3), ('danger', 'card', 3)]
        for a, b, least in need:
            self.assertGreaterEqual(round(contrast(c[a], c[b]), 2), least, '%s: %s on %s' % (name, a, b))

    def test_every_theme(self):
        back = {attr_of('bn_' + k): k for k in classic(False)}
        for name, items in styles().items():
            if name == 'Classic':
                continue
            self.check(name, {back[a]: v for a, v in items.items()})

    def test_classic_day_and_night(self):
        self.check('Classic day', classic(False))
        self.check('Classic night', classic(True))


class BackgroundHooks(unittest.TestCase):
    def test_three_marked_lines(self):
        lines = [l for l in BACKGROUND.read_text(encoding='utf-8').splitlines() if 'dev.peanuts.ui.Backdrop.' in l]
        self.assertEqual(len(lines), 3, lines)
        for l in lines:
            self.assertIn('// PEANUTS', l)
        joined = '\n'.join(lines)
        for call in ('Backdrop.draw(this, canvas)', 'Backdrop.moves(this)', 'Backdrop.taps(this, x, y)'):
            self.assertIn(call, joined)


class AfterAChoice(unittest.TestCase):
    """Choosing a theme makes Home again (Activity.recreate), and Android keeps its window: what hung on the old window must not stay twice"""
    UI = APP / 'main/java/dev/peanuts/ui'

    def test_one_focus_watcher_per_window(self):
        pad = (APP / 'main/java/dev/nxnative/android/PadFocus.java').read_text(encoding='utf-8')
        self.assertNotIn('addOnGlobalFocusChangeListener', pad)
        hook = [l for l in pad.splitlines() if 'FocusFrame.watch(' in l]
        self.assertEqual(len(hook), 1, hook)
        self.assertIn('dev.peanuts.ui.FocusFrame.watch(w.getDecorView(), (was, now) -> {', hook[0])
        self.assertIn('// PEANUTS', hook[0])
        frame = (self.UI / 'FocusFrame.java').read_text(encoding='utf-8')
        self.assertRegex(frame, r'was = WATCHERS\.put\(decor, new java\.lang\.ref\.WeakReference<>\(l\)\);\s*'
                                r'[^\n]*before = was == null \? null : was\.get\(\);\s*'
                                r'if \(before != null && o\.isAlive\(\)\) o\.removeOnGlobalFocusChangeListener\(before\);')

    def test_the_bottom_screen_stays_with_the_theme_page(self):
        self.assertIn('ThemePage.class.getName()', (self.UI / 'AppScreens.java').read_text(encoding='utf-8'))
        page = (self.UI / 'ThemePage.java').read_text(encoding='utf-8')
        self.assertRegex(page, r'Themes\.choose\(this, k\);\s*BottomScreen\.restyle\(\);')


def layered(prefix):
    """The styles PeanutsGround.* or PeanutsAccent.*: name -> {attr: colour}"""
    text = THEMES_XML.read_text(encoding='utf-8')
    return {n: dict(re.findall(r'<item name="(pn[A-Za-z0-9]+)">([^<]+)</item>', body))
            for n, body in re.findall(r'<style name="%s\.([A-Za-z]+)" parent="">(.*?)</style>' % prefix, text, re.S)}


def java_strings(java, name):
    return re.findall(r'"([a-z]+)"', re.search(r'%s = \{([^}]*)\}' % name, java).group(1))


def java_ints(java, name):
    return ['#' + x.upper() for x in re.findall(r'0x([0-9A-Fa-f]{8})', re.search(r'%s = \{([^}]*)\}' % name, java).group(1))]


class Custom(unittest.TestCase):
    """Custom is a ground and an accent put on one after the other (Themes.colours): together they set every colour, every pair is readable, and
    CustomTheme's lists are the overlay's styles"""
    JAVA = (APP / 'main/java/dev/peanuts/ui/CustomTheme.java').read_text(encoding='utf-8')

    def test_a_ground_and_an_accent_set_every_colour(self):
        attrs = {attr_of(n) for n in upstream()}
        grounds, accents = layered('PeanutsGround'), layered('PeanutsAccent')
        g_attrs = {frozenset(v) for v in grounds.values()}
        a_attrs = {frozenset(v) for v in accents.values()}
        self.assertEqual(len(g_attrs), 1)
        self.assertEqual(len(a_attrs), 1)
        g, a = next(iter(g_attrs)), next(iter(a_attrs))
        self.assertFalse(g & a)
        self.assertEqual(set(g | a), attrs)

    def test_the_lists_are_the_styles(self):
        grounds, accents = layered('PeanutsGround'), layered('PeanutsAccent')
        names = java_strings(self.JAVA, 'GROUNDS')
        self.assertEqual(sorted(n.capitalize() for n in names), sorted(grounds))
        self.assertEqual([grounds[n.capitalize()]['pnBg'] for n in names], java_ints(self.JAVA, 'GROUND_BG'))
        self.assertEqual([grounds[n.capitalize()]['pnText2'] for n in names], java_ints(self.JAVA, 'GROUND_QUIET'))
        acc = java_strings(self.JAVA, 'ACCENTS')
        self.assertEqual(sorted(accents), sorted([a.capitalize() + v for a in acc for v in ('Dark', 'Light')]))
        self.assertEqual([accents[a.capitalize() + 'Dark']['pnBanana'] for a in acc], java_ints(self.JAVA, 'ACCENT_COLOURS'))

    def test_every_pair_is_readable(self):
        back = {attr_of('bn_' + k): k for k in classic(False)}
        for g, gi in layered('PeanutsGround').items():
            for a, ai in layered('PeanutsAccent').items():
                if (g == 'Light') != a.endswith('Light'):
                    continue
                Readable().check('Custom %s %s' % (g, a), {back[k]: v for k, v in {**gi, **ai}.items()})

    def test_light_ground_takes_light_accents_and_bars(self):
        themes = THEMES_JAVA.read_text(encoding='utf-8')
        self.assertIn('(CustomTheme.light(c) ? "Light" : "Dark")', themes)
        self.assertIn('CUSTOM.equals(k) && CustomTheme.light(c)', themes)


class GameArtAndPictures(unittest.TestCase):
    UI = APP / 'main/java/dev/peanuts/ui'

    def test_game_art_colours_are_its_style(self):
        java = (self.UI / 'GameArt.java').read_text(encoding='utf-8')
        ga = styles()['GameArt']
        self.assertIn('GROUND = 0x%s' % ga['pnBg'][1:], java)
        self.assertIn('QUIET = 0x%s' % ga['pnText2'][1:], java)

    def test_a_banner_is_shown_sharp_and_whole_on_each_screen(self):
        java = (self.UI / 'GameArt.java').read_text(encoding='utf-8')
        self.assertIn('wide ? src.copy(Bitmap.Config.ARGB_8888, true) : Shade.blurred(', java)
        self.assertIn('new RectF(ox, oy, ox + vw, oy + vh)', java)
        self.assertIn('GameArt.paint(c, ctx, ox, oy, vw, vh)', (self.UI / 'Backdrop.java').read_text(encoding='utf-8'))

    def test_home_shows_the_theme_alone(self):
        self.assertNotIn('page.setBackground(', (self.UI / 'Library.java').read_text(encoding='utf-8'))

    def test_the_files_icons_have_their_colours(self):
        page = (self.UI / 'ThemePage.java').read_text(encoding='utf-8')
        self.assertEqual(page.count('r.addView(fileButton(') + page.count('if (custom) r.addView(fileButton('), 3)   # export counts twice
        self.assertIn('Icons.get(this, icon, Icons.Ink.NORMAL)', page)

    def test_game_art_hears_the_focus(self):
        bottom = (self.UI / 'BottomScreen.java').read_text(encoding='utf-8')
        self.assertRegex(bottom, r'static void focus\(Card c, BuildInfo b\) \{\s*if \(c != null\) GameArt\.focus\(c\.titleId\);')

    def test_pictures_come_back_to_game_options(self):
        lib = (self.UI / 'LibrarySettings.java').read_text(encoding='utf-8')
        self.assertIn('if (GamePictures.result(a, request, result, data)) return true;', lib)
        page = (self.UI / 'GamePage.java').read_text(encoding='utf-8')
        self.assertRegex(page, r'case GameAreas\.OPTIONS:\s*GamePictures\.rows\(a, body, f\.titleId, f\.again\);')
        pics = (self.UI / 'GamePictures.java').read_text(encoding='utf-8')
        self.assertEqual(re.search(r'REQ_COVER = (\d+), REQ_BANNER = (\d+)', pics).groups(), ('88', '89'))   # after the Theme page's 87

    def test_a_chosen_cover_stays_where_the_games_own_icon_comes_later(self):
        panel = (APP / 'main/java/dev/nxnative/android/InGamePanel.java').read_text(encoding='utf-8')
        hook = [l for l in panel.splitlines() if 'GamePictures.ownCover' in l]
        self.assertEqual(len(hook), 1, hook)
        self.assertIn('m.icon != null && !dev.peanuts.ui.GamePictures.ownCover(a, id)', hook[0])
        self.assertTrue(hook[0].rstrip().endswith('// PEANUTS: a cover the player chose stays (dev.peanuts.ui.GamePictures)'))
        page = (self.UI / 'GamePage.java').read_text(encoding='utf-8')
        self.assertIn('icon != null && !chosen && cover.getDrawable() == null', page)



class Winter(unittest.TestCase):
    """Winter, the limited theme: not on the Theme page until a file unlocks it (ThemeUnlock, on the JVM), the file peanuts/scripts/theme_unlock.py makes"""
    UI = APP / 'main/java/dev/peanuts/ui'

    def test_hidden_until_unlocked(self):
        java = THEMES_JAVA.read_text(encoding='utf-8')
        self.assertNotIn('WINTER', re.search(r'String\[\] ALL = \{([^}]*)\}', java).group(1))
        self.assertIn('static final String[] LIMITED = {WINTER};', java)
        self.assertIn('if (WINTER.equals(k) && !unlocked(c, k)) k = CLASSIC;', java)
        page = (self.UI / 'ThemePage.java').read_text(encoding='utf-8')
        self.assertIn('for (String k : Themes.shown(this))', page)
        self.assertNotIn('Themes.ALL', page)

    def test_import_tries_the_unlock_first(self):
        page = (self.UI / 'ThemePage.java').read_text(encoding='utf-8')
        i = page.index('ThemeUnlock.themeOf(file, ThemeUnlock.KNOWN)')
        self.assertLess(i, page.index('CustomTheme.importFrom(app, new java.io.ByteArrayInputStream(file))'))
        self.assertIn('files(custom)', page)   # Import shows whatever theme is in use

    def test_the_app_has_only_the_hash(self):
        src = (self.UI / 'ThemeUnlock.java').read_text(encoding='utf-8')
        known = re.findall(r'\{"(\w+)", "([0-9a-f]+)"\}', src)
        self.assertEqual([k for k, _ in known], ['winter'])
        self.assertEqual(len(known[0][1]), 64)

    def test_the_script_writes_what_the_app_reads(self):
        import importlib.util
        import io
        import zipfile
        spec = importlib.util.spec_from_file_location('theme_unlock', REPO / 'peanuts/scripts/theme_unlock.py')
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        src = (self.UI / 'ThemeUnlock.java').read_text(encoding='utf-8')
        self.assertIn('ENTRY = "%s"' % mod.ENTRY, src)
        b = io.BytesIO()
        mod.make('winter', 'TEST-CODE', b)
        with zipfile.ZipFile(b) as z:
            self.assertEqual(z.read(mod.ENTRY).decode(), 'theme=winter\ncode=TEST-CODE\n')
        self.assertRegex(mod.new_code(), r'^([A-Z2-9]{5}-){4}[A-Z2-9]{5}$')

    @unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
    def test_jvm(self):
        with tempfile.TemporaryDirectory(prefix='themeunlock_') as t:
            subprocess.run(['javac', '-encoding', 'UTF-8', '-Xlint:all', '-Werror', '-d', t, str(self.UI / 'ThemeUnlock.java'),
                            str(APP / 'jvmtest/java/dev/peanuts/ui/ThemeUnlockJvmTest.java')], check=True)
            r = subprocess.run(['java', '-cp', t, 'dev.peanuts.ui.ThemeUnlockJvmTest'], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertRegex(r.stdout, r'^ok \d+')

    def test_every_part_follows_the_theme(self):
        self.assertIn('case Themes.WINTER: Winter.paint(', (self.UI / 'Backdrop.java').read_text(encoding='utf-8'))
        self.assertIn('Winter.ring(c, p, cx, cy, r, d, alpha);', (self.UI / 'ThemeRing.java').read_text(encoding='utf-8'))
        self.assertIn('winter ? Winter.cane(c) : new ClipDrawable(', (self.UI / 'Strip.java').read_text(encoding='utf-8'))
        self.assertTrue((RES / 'drawable/pn_icon_winter.xml').is_file())


if __name__ == '__main__':
    unittest.main()
