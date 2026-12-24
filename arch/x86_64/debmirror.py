"""Open a pinned Debian package, also after Debian has moved on to a newer version of it.

deb.debian.org keeps only the versions in the current indices, so a pinned URL ends with 404 as soon as the package gets
an update. snapshot.debian.org keeps every version that ever was in the archive: open() asks it for the same path on a
day when the pinned versions were current, and then through its index by file name. Nothing here decides whether a file is
good: the callers check its size and SHA-256 against the lock whichever server it came from.
"""
import json
import re
import urllib.error
import urllib.parse
import urllib.request

LIVE = 'https://deb.debian.org/'
SNAPSHOT = 'https://snapshot.debian.org/'
DAYS = ('20261101T000000Z', '20260901T000000Z')      # days with the pinned versions in the archive
DEB = re.compile(r'(?P<name>[a-z0-9][a-z0-9+.-]+)_(?P<version>[A-Za-z0-9.+~-]+)_(?:amd64|i386|all)\.deb')


def first_seen(leaf):
    """The snapshot URL of a .deb by its file name (the file name leaves out the version's epoch, so the version is
    looked for in the package's list), or None."""
    match = DEB.fullmatch(leaf)
    if not match: return None
    package = urllib.parse.quote(match['name'], safe='')
    with urllib.request.urlopen(SNAPSHOT + f'mr/binary/{package}/', timeout=60) as response: versions = json.load(response)['result']
    for version in (v['binary_version'] for v in versions):
        if version.split(':', 1)[-1] != match['version']: continue
        with urllib.request.urlopen(SNAPSHOT + f'mr/binary/{package}/{urllib.parse.quote(version, safe="")}/binfiles?fileinfo=1', timeout=60) as response:
            entries = json.load(response)['fileinfo']
        for entry in (e for files in entries.values() for e in files):
            if entry['name'] == leaf and entry['archive_name'] in ('debian', 'debian-security') and re.fullmatch(r'\d{8}T\d{6}Z', entry['first_seen']):
                return f"{SNAPSHOT}archive/{entry['archive_name']}/{entry['first_seen']}{entry['path']}/{leaf}"
    return None


def places(url):
    yield url
    if not url.startswith(LIVE): return
    area, _, rest = url[len(LIVE):].partition('/')
    for day in DAYS: yield f'{SNAPSHOT}archive/{area}/{day}/{rest}'
    found = first_seen(rest.rsplit('/', 1)[-1])
    if found: yield found


def open(url, timeout=120):
    """urlopen(url), or the same file from Debian's archive when the live mirror no longer has it."""
    missing = None
    for place in places(url):
        try: return urllib.request.urlopen(place, timeout=timeout)
        except urllib.error.HTTPError as error:
            if error.code != 404: raise
            missing = missing or error
    raise missing
