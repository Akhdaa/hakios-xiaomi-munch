#!/usr/bin/env python3
# Based on xiongnemo/hakios-alioth f2fcb79 sysimage/select-system.py.
"""Choose the part of the Darwin root filesystem that goes into the in-memory system image.

usage: select-system.py rootfs.slt system.files system.manifest

rootfs.slt is the technical listing of the root filesystem image ("7z l -slt rootfs.dmg").
Two files are written:
  system.files      the regular files to extract ("7z x -orootfs rootfs.dmg @system.files")
  system.manifest   every chosen file, directory and symbolic link with its owner, group and mode,
                    tab separated: mode(octal, with the type bits) uid gid path [link target].
                    tools/apfs/mkapfs.py builds the image from the extracted files and this manifest,
                    because extraction on Linux keeps neither owners nor all of the symlinks.

The whole root is 7.9 GB and the kernel on the phone has about 4 GB of RAM for everything, so:
  - programs, libraries and their data outside the framework directories are taken whole;
  - from the framework directories (the code itself is in the dyld shared cache) what a
    program may open at run time and is not huge: property lists, string tables, resources,
    plug-ins, and the XPC services and helper executables bundled with frameworks;
  - the applications (the home screen is made of their icons), without their media; those that Darwin
    keeps in /private/var/staged_system_apps until its first boot installs them (Maps, Notes,
    Weather, ...) are put straight into /Applications, where they are system applications like
    the rest: system.files names them where they are in the image, system.manifest where they go
    (userland/build.sh moves the extracted files);
  - machine-learning models, localizations outside English and Chinese, media and GPU shader libraries
    are left out, and so are a few very big daemons that have nothing to do with the display;
  - /Library (the wallpapers, regional tables) without its sounds;
  - of pictures, what the user interface itself is drawn with: small images, asset catalogs of
    moderate size; the fonts, the two biggest (colour emoji and Chinese) made smaller by unpack.sh;
  - the empty LANGUAGE.lproj directories of the bundles whose strings are in one .loctable file
    for all languages: they are how CoreFoundation knows which languages a bundle has, and
    without them every string comes out as its key.
"""
import os
import re
import stat
import sys

WHOLE = ('usr/libexec/', 'usr/sbin/', 'usr/bin/', 'usr/lib/', 'usr/share/', 'sbin/', 'bin/', 'private/etc/',
         'System/Library/', 'Applications/', 'Library/')
# ... except these parts of /System/Library: big, and not needed to get a picture on the screen
# (not OnBoardingBundles, the privacy notices: an application's first screen links to its notice, and
# News refuses to start without its own -- "a legal requirement"; nor Health, the plug-ins the Health
# application and its daemon are made of: both stop with a fatal error when the directory is not there.
# Of Health only the pictures and films of the activity awards are left out, see SKIP_PREFIX and HEALTH)
# xiongnemo/hakios-alioth (bea7a2a) keeps ProductDocuments for Settings' Legal & Regulatory pane.
# Carrier Bundles (26 MB) stay: without them CommCenter matches no SIM to a carrier and Settings'
# About shows the carrier as not available.
SKIP_SYSTEM_LIBRARY = ('LinguisticData', 'PreinstalledAssetsV2', 'NanoTimeKit', 'Audio',
                       'Assistant',
                       'VideoProcessors', 'ScreenReader', 'Photos', 'NanoPreferenceBundles',
                       'ImagingNetworks', 'AppPlaceholders', 'UserNotifications',
                       'Caches')
# the accessibility bundles (62 MB, 415 of them): what iOS loads into a process once an accessibility feature is on.
# Their servers are in them -- backboardd's job names com.apple.accessibility.AXBackBoardServer, which only
# BackBoard.axbundle answers -- so without them Smart Invert, Classic Invert and AssistiveTouch did nothing.
# The ones of the system as a whole (12 MB): UIKit's, SpringBoard's, backboardd's, Control Center's, Settings',
# Safari's and WebKit's, every UI service (AssistiveTouch, Zoom, the display filters) and the plain bundles
# (InvertColorsManager, Guided Access); not those of single applications (xiongnemo/hakios-alioth 37104be).
ACCESSIBILITY = 'System/Library/AccessibilityBundles/'
ACCESSIBILITY_WANTED = re.compile(
    r'[^/]+\.(axuiservice|bundle|axbundlemap)$|(UIKit|SpringBoard\w*|BackBoard\w*|ControlCenter\w*|UserNotificationsUIKit|'
    r'Preferences\w*|AccessibilitySettings\w*|QuartzCore|FrontBoard\w*|WebKit\w*|MobileSafari\w*)\.axbundle$')


def accessibility_unwanted(path):
    """a path in an accessibility bundle left out (see ACCESSIBILITY_WANTED)"""
    if not path.startswith(ACCESSIBILITY) or path == ACCESSIBILITY.rstrip('/'):
        return False
    return not ACCESSIBILITY_WANTED.match(path[len(ACCESSIBILITY):].split('/')[0])


FRAMEWORKS = ('System/Library/Frameworks/', 'System/Library/PrivateFrameworks/')
SMALL = 4 << 20
# never from frameworks: machine-learning models, sound and video, big tables.
# (Not the data models, .mom: an application that keeps its data with Core Data dies without its
# model -- Notes did; nor the animations and vector pictures the interface is drawn with.)
# Keep Metal shader resources within the size limits, as in xiongnemo/hakios-alioth.
# SpriteKit passes a nil path to NSURL when its default.metallib is missing.
SKIP_EXT = ('.weights', '.weights_nonane', '.mov', '.pcm', '.scnz', '.espresso.net',
            '.espresso.shape', '.caf', '.m4a', '.aiff', '.mp4', '.heic', '.wav', '.art', '.scube',
            '.ds', '.dat', '.bin')
# ... but '.dat' and '.bin' are also what these keep the tables in that the user interface is made with:
# the layouts of the on-screen keyboard, the emoji, the list of public domain suffixes
DATA_FRAMEWORKS = tuple(f'System/Library/{name}.framework/' for name in (
    'PrivateFrameworks/TextInputUI', 'PrivateFrameworks/CoreEmoji', 'Frameworks/CFNetwork'))
# never from applications: their sound, video and 3D content
SKIP_APP_EXT = ('.mov', '.mp4', '.m4a', '.caf', '.wav', '.heic', '.aiff', '.scnz', '.usdz')
# pictures the user interface is drawn with: small images, and asset catalogs up to this size
# (the one with all the SF Symbols alone is 170 MB and is left out)
MAX_ASSET_CATALOG = 4 << 20
# fonts: all but the very big ones; those two -- the colour emoji, 130 MB, and PingFang, the Chinese faces, 74 MB --
# are taken and made smaller after extraction (unpack.sh, ../tools/font_trim.py): the emoji without their biggest
# bitmaps (59 MB), PingFang with the regular and semibold faces for simplified, traditional and Hong Kong Chinese,
# both those programs name and the hidden ones (".PingFangSC-Regular") the system font falls back to
# (26 MB). Without them Safari and the rest drew emoji and Chinese characters as boxes with a question mark.
MAX_FONT = 25 << 20
TRIMMED_FONTS = ('System/Library/Fonts/CoreAddition/AppleColorEmoji-160px.ttc',
                 'System/Library/Fonts/LanguageSupport/PingFang.ttc')
# string tables hold every language; the biggest (Shortcuts' actions, Home) are 5-12 MB
MAX_STRING_TABLE = 16 << 20
# applications waiting here to be installed by the first boot go to /Applications instead
STAGED_APPS = 'private/var/staged_system_apps/'
# frameworks whose pictures are wanted whatever their size
ALL_PICTURES = ('System/Library/PrivateFrameworks/ProgressUI.framework/',)
# ... and asset catalogs: the SF Symbols (UIKit crashes on the first system image without them)
BIG_CATALOGS = ('System/Library/PrivateFrameworks/SFSymbols.framework/',)
# framework files over SMALL that a supported feature needs: the Files picker's remote view
# (UIDocumentPickerViewController asks pkd for this extension; without its executable the IPA
# Installer's "Choose File" failed with "The requested app extension could not be found")
BIG_FRAMEWORK_FILES = {
    'System/Library/PrivateFrameworks/DocumentManagerUICore.framework/PlugIns/'
    'com.apple.DocumentManager.Service.appex/com.apple.DocumentManager.Service',
}
# taken whole in principle, but not these: big and of no use until much later
# (/Library is the wallpapers and a few tables of regional settings, apart from the sounds)
HEALTH = 'System/Library/Health/'
SKIP_PREFIX = ('usr/share/tokenizer/', 'usr/share/firmware/', 'usr/share/mecabra/',
               'usr/standalone/', 'Library/Audio/',
               HEALTH + 'Assets/FitnessUIAssets.bundle/',
               # Xcode Previews: a home screen icon for Xcode's live previews, of no use without a Mac's Xcode
               'Applications/Xcode Previews.app/') + \
    tuple(f'System/Library/{name}/' for name in SKIP_SYSTEM_LIBRARY)
BIG_PROGRAM = 10 << 20           # big daemons are omitted unless a supported feature needs them
BIG_PROGRAMS_USED = {'usr/libexec/locationd'}  # the GNSS=1 image's opted-in launch job
# sound, outside the directories above: the virtual audio device, a plug-in that all of mediaserverd's
# audio goes through, with its tunings (signal processing chains) for this model and for any, and the
# system's own sounds. Not the neural networks among the tunings, nor the sounds of the watch.
AUDIO = ('Library/Audio/Plug-Ins/', 'Library/Audio/Tunings/D22/', 'Library/Audio/Tunings/Generic/',
         'System/Library/Audio/UISounds/')
SKIP_AUDIO = ('System/Library/Audio/UISounds/nano/',)
# Empty localization directories advertise the language when strings live in a .loctable.
KEEP_LANG = ('en', 'Base', 'English', 'en_US', 'en_GB',
             'zh_CN', 'zh-Hans', 'zh_Hans', 'zh_TW', 'zh-Hant', 'zh_Hant', 'zh_HK', 'zh-HK')

# Based on thyids/hakios-xiaomi-munch 908d271. Keep the English and Chinese IME
# data and its common script assets while leaving other keyboard data trimmed.
LINGUISTIC_DATA = 'System/Library/LinguisticData/'
LINGUISTIC_LANG = {'en', 'zh', 'zh-Hans', 'zh-Hant', 'Hans', 'Hant', 'Latn', 'root'}


def kept_linguistic_data(path):
    # ZH_IME=1 only: about 255 MiB more in the RAM system image
    if os.environ.get('ZH_IME') != '1' or not path.startswith(LINGUISTIC_DATA):
        return False
    top = path[len(LINGUISTIC_DATA):].split('/', 1)[0]
    if top.startswith('RequiredAssets_') and top.endswith('.bundle'):
        top = top[len('RequiredAssets_'):-len('.bundle')]
        return top in LINGUISTIC_LANG
    return top in LINGUISTIC_LANG or top == 'Info.plist'


def entries(listing):
    """Yield one dict per entry of a 7z technical listing."""
    entry = {}
    for line in open(listing, errors='replace'):
        line = line.rstrip('\n')
        if not line:
            if 'Path' in entry and 'Mode' in entry:
                yield entry
            entry = {}
        elif ' = ' in line or line.endswith(' ='):
            key, _, value = line.partition(' =')
            entry[key] = value[1:] if value.startswith(' ') else value
    if 'Path' in entry and 'Mode' in entry:
        yield entry


def mode_bits(text):
    """'-rwsr-xr-x' -> st_mode"""
    kinds = {'-': stat.S_IFREG, 'd': stat.S_IFDIR, 'l': stat.S_IFLNK}
    if text[0] not in kinds:
        return None
    mode = kinds[text[0]]
    for i, ch in enumerate(text[1:10]):
        if ch in 'rwxst':
            mode |= 0o400 >> i
        if ch in 'sS' and i == 2:
            mode |= stat.S_ISUID
        if ch in 'sS' and i == 5:
            mode |= stat.S_ISGID
        if ch in 'tT' and i == 8:
            mode |= stat.S_ISVTX
        if ch in 'ST':
            mode &= ~(0o400 >> i)
    return mode


def wanted_file(path, size):
    if kept_linguistic_data(path):
        return True
    lproj = re.search(r'/([^/]+)\.lproj/', path)
    if lproj and lproj.group(1) not in KEEP_LANG:
        return False
    if path.startswith(AUDIO):
        return not path.startswith(SKIP_AUDIO) and '.espresso.' not in path
    if path.startswith(SKIP_PREFIX) or accessibility_unwanted(path):
        return False
    if path.startswith('System/Library/Fonts/'):
        return size <= MAX_FONT or path in TRIMMED_FONTS
    if path.startswith(ALL_PICTURES) and path.lower().endswith('.png'):
        return True
    if path.startswith(('usr/libexec/', 'usr/sbin/')):
        return size <= BIG_PROGRAM or path in BIG_PROGRAMS_USED
    if path.startswith(('Applications/', HEALTH)):
        return not path.lower().endswith(SKIP_APP_EXT) and '.mlmodelc/' not in path
    if path.startswith(FRAMEWORKS):
        if path in BIG_FRAMEWORK_FILES:
            return True
        if re.search(r'/(XPCServices|Support|Helpers)/', path):
            return size <= 32 << 20 and not path.lower().endswith(('.png', '.car', '.loctable', '.caml'))
        if path.endswith('.car'):
            return size <= MAX_ASSET_CATALOG or path.startswith(BIG_CATALOGS)
        if path.endswith('.loctable'):
            return size <= MAX_STRING_TABLE
        if path.startswith(DATA_FRAMEWORKS) and path.lower().endswith(('.dat', '.bin')):
            return size <= SMALL
        # the program of an app extension, right inside NAME.appex, as big as the helpers above may be: an
        # extension whose program is not there is no extension at all. Five are over SMALL, 31 MB, all of the
        # Files machinery -- among them the document picker's and "On My iPhone" (LocalStorageFileProvider)
        # (xiongnemo/hakios-alioth select-system.py)
        if re.search(r'/PlugIns/[^/]+\.appex/[^/]+$', path) and not path.lower().endswith(SKIP_EXT):
            return size <= 32 << 20
        return size <= SMALL and not path.lower().endswith(SKIP_EXT) and '.mlmodelc/' not in path
    return path.startswith(WHOLE)


def main():
    listing, files_out, manifest_out = sys.argv[1:4]
    meta = {}                   # path in our image -> (mode, uid, gid, target, size)
    source = {}                 # ... -> path in Apple's image, where that is another
    for e in entries(listing):
        mode = mode_bits(e['Mode'])
        path = e['Path']
        if mode is None:
            continue
        if path.startswith(STAGED_APPS):
            source['Applications/' + path[len(STAGED_APPS):]] = path
            path = 'Applications/' + path[len(STAGED_APPS):]
        elif path.startswith('private/var/'):
            continue
        meta[path] = (mode, int(e.get('User ID') or 0), int(e.get('Group ID') or 0),
                      e.get('Symbolic Link', ''), int(e.get('Size') or 0))

    chosen = set()
    for path, (mode, uid, gid, target, size) in meta.items():
        if stat.S_ISREG(mode):
            keep = wanted_file(path, size)
        elif stat.S_ISLNK(mode):
            # a symlink costs nothing: keep every one that lives where we take anything at all
            keep = '/' not in path or kept_linguistic_data(path) or \
                (path.startswith(WHOLE) and not path.startswith(SKIP_PREFIX) and not accessibility_unwanted(path))
        else:
            # (the sound plug-ins' too: Library/Audio is skipped but for AUDIO, and without its en.lproj the
            # virtual audio device's port names came out NULL -- mediaserverd died naming the microphone)
            lproj = re.search(r'/([^/]+)\.lproj$', path)
            keep = '/' not in path or path in ('private/var', 'private/tmp', 'private/etc', 'private/preboot',
                                               'private/xarts', 'private') or \
                bool(lproj) and lproj.group(1) in KEEP_LANG and not accessibility_unwanted(path) and \
                (path.startswith(WHOLE) and not path.startswith(SKIP_PREFIX) or
                 path.startswith(AUDIO) and not path.startswith(SKIP_AUDIO))
        if keep:
            chosen.add(path)
    # every directory on the way to something chosen
    for path in list(chosen):
        while '/' in path:
            path = path.rsplit('/', 1)[0]
            chosen.add(path)

    total = count = 0
    with open(files_out, 'w') as files, open(manifest_out, 'w') as manifest:
        for path in sorted(chosen):
            if path not in meta:
                continue
            mode, uid, gid, target, size = meta[path]
            manifest.write(f'{mode:o}\t{uid}\t{gid}\t{path}\t{target if stat.S_ISLNK(mode) else ""}\n')
            if stat.S_ISREG(mode):
                files.write(source.get(path, path) + '\n')
                total += size
                count += 1
    print(f'select-system: {count} files, {total / 1048576:.0f} MB; {len(chosen)} entries in the manifest')


if __name__ == '__main__':
    main()
