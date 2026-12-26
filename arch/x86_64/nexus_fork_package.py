"""Offline, strictly bounded Nexus Fork projects.

NXFORK/1 uses LF-terminated UTF-8 lines for magic, SHA-256 of all remaining
bytes, runtime, title, chapter, then one or more "name bytecount" records.
Each record carries exactly bytecount text bytes and a delimiter LF. There
is no archive extraction, command, URL fetch or desktop image. A checksum
detects corruption only. Review the selected files and metadata before sharing.
"""
import base64
import hashlib
import io
import os
from pathlib import Path
import re
import stat
import tempfile

RUNTIME = 'aurora-lab-v1'
MAX_FILES = 24
MAX_FILE = 256 << 10
MAX_TOTAL = 1 << 20
MAX_BLOB = MAX_TOTAL + 2048
MAX_LINK = 8192
_PREFIX = 'nexusfork:'
_MAGIC = b'NXFORK/1\n'
_TYPES = frozenset('txt md rst csv tsv json toml yaml yml xml html htm css js mjs jsx ts tsx c h cc cpp '
                   'hpp rs go java kt py rb lua sh sql asm s swift cs php r dart'.split())
_DEVICE = re.compile(r'(?:con|prn|aux|nul|conin\$|conout\$|(?:lpt|com)[0-9¹²³]) *(?:\.|$)', re.I)
_PRIVATE = frozenset('.ssh .aws .azure .gnupg .env .git .config .cache .nexusos .kube .docker .mozilla '
                     '.password-store .credentials .secrets .netrc .npmrc .pypirc keyrings'.split())
_SENSITIVE = re.compile(r'(?:^|[._-])(?:secrets?|passwords?|passwd|credentials?|cookies?|tokens?|id_rsa|id_ed25519|'
                        r'id_ecdsa|id_dsa|api[_-]?keys?|private[_-]?keys?|env|keyring|shadow|netrc)(?:[._-]|$)', re.I)
# Conservative tripwires for common pasted credentials. These cannot identify every secret.
_SECRET = re.compile(
    r'-----BEGIN [A-Z0-9 ]{0,32}PRIVATE KEY-----|'
    r'(?:password|passwd|secret|token|api[_-]?key|access[_-]?key|private[_-]?key|authorization|cookie)'
    r'["\x27]?\s*[:=]\s*\S|'
    r'Bearer\s+[a-z0-9._~-]{8,}|(?:AKIA|ASIA)[A-Z0-9]{16}|gh[pousr]_[a-z0-9]{20,}|'
    r'github_pat_[a-z0-9_]{20,}|sk-[a-z0-9_-]{20,}|'
    r'://[^/\s:@]{1,128}:[^/\s@]{1,256}@', re.I)


def _review(text):
    if _SECRET.search(text):
        raise ValueError('Possible credentials in the project. Review the text and remove secrets first.')


def validate_title(title, chapter):
    for value, limit, field in ((title, 80, 'title'), (chapter, 48, 'chapter')):
        if (not isinstance(value, str) or len(value) > limit or not value.isprintable()
                or len(value.encode()) > limit or (field == 'title' and not value.strip())):
            raise ValueError(f'Use a printable {field} up to {limit} UTF-8 bytes.')
        _review(value)


def validate_name(name):
    # fatput creates N0000001, N0000002, ... as 8.3 aliases for long names.
    if (not isinstance(name, str) or not re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.-]{0,47}', name)
            or re.match(r'[nN][0-9]{7}\.', name)
            or '..' in name or _DEVICE.match(name) or _SENSITIVE.search(name)
            or '.' not in name or name.rsplit('.', 1)[1].lower() not in _TYPES):
        raise ValueError('Choose a non-sensitive source or text file with a simple name up to 48 characters.')


def _check_files(files):
    if not isinstance(files, dict) or not 1 <= len(files) <= MAX_FILES:
        raise ValueError('Choose between 1 and 24 files.')
    total = 0
    seen = set()
    for name, data in files.items():
        validate_name(name)
        if name.lower() in seen:
            raise ValueError('Filenames must be unique even when ignoring case.')
        seen.add(name.lower())
        if not isinstance(data, bytes) or len(data) > MAX_FILE:
            raise ValueError('Files must be UTF-8 text up to 256 KiB each.')
        total += len(data)
        if total > MAX_TOTAL:
            raise ValueError('Choose at most 1 MiB of text.')
        text = data.decode('utf-8-sig')
        if not text.translate({9: None, 10: None, 13: None, 0x200c: None, 0x200d: None}).isprintable():
            raise ValueError(f'Unsupported control or binary data in {name}.')
        _review(text)


def pack(title, chapter, files):
    """Encode only the supplied files. Identical inputs produce identical bytes."""
    validate_title(title, chapter)
    _check_files(files)
    body = bytearray(f'{RUNTIME}\n{title}\n{chapter}\n'.encode())
    for name, data in sorted(files.items()):
        body.extend(f'{name} {len(data)}\n'.encode())
        body.extend(data)
        body.append(10)
    return _MAGIC + hashlib.sha256(body).hexdigest().encode() + b'\n' + body


def unpack(blob):
    """Parse untrusted bytes without writing to disk or evaluating any project text."""
    if not isinstance(blob, bytes) or len(blob) > MAX_BLOB or not blob.startswith(_MAGIC):
        raise ValueError('Expected a Nexus Fork v1 project up to 1 MiB.')
    stream = io.BytesIO(blob)
    stream.seek(len(_MAGIC))
    checksum = stream.readline(65)
    if checksum != hashlib.sha256(blob[stream.tell():]).hexdigest().encode() + b'\n':
        raise ValueError('Damaged Nexus Fork project. Checksum mismatch.')

    def line(limit):
        value = stream.readline(limit + 1)
        if not value.endswith(b'\n'):
            raise ValueError('Malformed project header.')
        return value[:-1].decode('utf-8')

    if line(32) != RUNTIME:
        raise ValueError('This project requires a different desktop runtime.')
    title, chapter = line(80), line(48)
    validate_title(title, chapter)
    files = {}
    while stream.tell() < len(blob):
        name, _, size = line(55).partition(' ')
        validate_name(name)
        if (len(files) >= MAX_FILES or name in files or not re.fullmatch(r'0|[1-9][0-9]{0,5}', size)
                or int(size) > MAX_FILE):
            raise ValueError('Invalid file count, duplicate name or invalid size.')
        files[name] = stream.read(int(size))
        if stream.read(1) != b'\n':
            raise ValueError('Truncated project file.')
    _check_files(files)
    return title, chapter, files


def _local(source):
    """Check parent directories in order, without resolving a link to discover its target."""
    raw = os.fspath(source)
    if not isinstance(raw, str) or not raw or not raw.isprintable():
        raise ValueError('Choose a local file.')
    normal = raw.replace('\\', '/')
    # Check before conversion to Path or any stat. No UNC, devices, URLs, or alternate streams.
    if os.name == 'nt' and re.match(r'^[a-zA-Z]:/', normal):
        normal = normal[2:]
    if normal.startswith(('//', '/??/')) or ':' in normal:
        raise ValueError('Only ordinary local files are supported.')
    path = Path(raw).absolute()
    if any(part in ('..', '.') or part.endswith(('.', ' ')) or _DEVICE.match(part)
           or part.lower() in _PRIVATE for part in path.parts[1:]):
        raise ValueError('Choose a local file outside private settings and credentials folders.')
    if os.name == 'nt':
        import ctypes
        if not re.fullmatch('[a-zA-Z]:', path.drive) or ctypes.windll.kernel32.GetDriveTypeW(path.anchor) not in (2, 3, 6):
            raise ValueError('Use a local drive.')
    for parent in reversed(path.parents):
        info = parent.lstat()
        if not stat.S_ISDIR(info.st_mode) or getattr(info, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise ValueError('Choose a local folder without links or junctions.')
    return path


def _load(path, limit):
    before = path.lstat()
    if (not stat.S_ISREG(before.st_mode) or before.st_nlink != 1 or before.st_size > limit
            or getattr(before, 'st_file_attributes', 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT):
        raise ValueError('Choose a regular file within size limits. Links are disabled.')
    with path.open('rb') as file:
        if not os.path.samestat(before, os.fstat(file.fileno())):
            raise ValueError('File changed during selection.')
        data = file.read(limit + 1)
        after = os.fstat(file.fileno())
    if len(data) != before.st_size or after.st_size != before.st_size or after.st_mtime_ns != before.st_mtime_ns:
        raise ValueError('File changed during selection.')
    return data


def collect(paths):
    """Read individual files selected by the sender, never a directory tree."""
    files = {}
    total = 0
    for source in paths:
        path = _local(source)
        validate_name(path.name)
        if path.name in files or len(files) >= MAX_FILES:
            raise ValueError('Choose up to 24 different files.')
        data = _load(path, MAX_FILE)
        total += len(data)
        if total > MAX_TOTAL:
            raise ValueError('Choose at most 1 MiB of text.')
        files[path.name] = data
    _check_files(files)
    return files


def _project_path(source):
    path = _local(source)
    if path.suffix.lower() != '.nxfork':
        raise ValueError('Choose a .nxfork file.')
    return path


def write(path, blob):
    """Publish only complete packages and never replace an existing file."""
    unpack(blob)
    publish(_project_path(path), blob)


def publish(target, blob):
    """Commit a validated lesson file without replacing an existing destination."""
    with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as handle:
        temp = Path(handle.name)
        try:
            handle.write(blob)
            handle.flush()
            os.fsync(handle.fileno())
            handle.close()
            if os.name == 'nt':
                temp.rename(target)  # Windows rename fails if target already exists.
            else:
                os.link(temp, target)
        finally:
            handle.close()
            temp.unlink(missing_ok=True)


def link(blob):
    """Small projects fit directly in a copyable string. No upload, no encryption."""
    unpack(blob)
    value = _PREFIX + base64.urlsafe_b64encode(blob).decode().rstrip('=')
    if len(value) > MAX_LINK:
        raise ValueError('Too large for an inline link. Send the .nxfork file instead.')
    return value


def read(source):
    """Return validated bytes from a local project file or a self-contained link."""
    if isinstance(source, str) and source.startswith(_PREFIX):
        if len(source) > MAX_LINK or not re.fullmatch(r'[A-Za-z0-9_-]+', source[len(_PREFIX):]):
            raise ValueError('Invalid or oversized Nexus Fork link.')
        token = source[len(_PREFIX):]
        blob = base64.urlsafe_b64decode(token + '=' * (-len(token) % 4))
        if link(blob) != source:
            raise ValueError('Invalid Nexus Fork link encoding.')
    else:
        blob = _load(_project_path(source), MAX_BLOB)
        unpack(blob)
    return blob
