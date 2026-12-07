"""Move legacy xAdmin site data offline. The default is a read-only dry run."""

import argparse
import ctypes
from pathlib import Path
import os
import stat
import sys


DIRECTORIES = ('db', 'forms', 'install', 'options', 'plugin_data')
LOCK = '.xadmin-data-layout-migration.lock'
REPARSE = getattr(stat, 'FILE_ATTRIBUTE_REPARSE_POINT', 0)
FILES = (stat.S_IFDIR, stat.S_IFREG)


def entry(path):
    # exists()/is_dir() would miss a dangling symlink or follow a junction.
    try:
        return path.lstat()
    except FileNotFoundError:
        return None


def plain(info, test):
    return (info is not None and not (getattr(info, 'st_file_attributes', 0) & REPARSE)
            and test(info.st_mode))


def directory(path, info):
    if not plain(info, stat.S_ISDIR):
        raise ValueError(f'Not a plain directory (missing, link, reparse point or wrong type): {path}')
    if not info.st_ino:
        raise ValueError(f'Cannot verify directory identity: {path}')
    return info


def same_directory(info, original):
    return plain(info, stat.S_ISDIR) and os.path.samestat(info, original)


def site_root(path):
    if '..' in path.parts or (path.anchor and not path.is_absolute()):
        raise ValueError('--root must not contain .. or use a partially qualified path')
    root = path if path.is_absolute() else Path.cwd() / path
    if root == root.parent:
        raise ValueError('Refusing to migrate a filesystem root')
    # Do not resolve() away aliases; reject them all the way to the volume root.
    for parent in (*reversed(root.parents), root):
        directory(parent, entry(parent))
    if not plain(entry(root / 'xs.json'), stat.S_ISREG):
        raise ValueError(f'Expected an application root containing a regular xs.json: {root}')
    return root


def check_tree(path, filesystem):
    # Only inspect metadata. Move the directory itself; do not copy/filter files
    # or open SQLite, so WAL, SHM, rollback journals and backups stay together.
    pending = [path]
    while pending:
        with os.scandir(pending.pop()) as contents:
            for child in contents:
                # Windows DirEntry.stat() does not return a device ID.
                info = os.lstat(child.path)
                if info.st_dev != filesystem or not plain(info, lambda mode: stat.S_IFMT(mode) in FILES):
                    raise ValueError(f'Not a plain file or directory on the same filesystem: {child.path}')
                if stat.S_ISDIR(info.st_mode):
                    pending.append(child.path)


def plan(root):
    if entry(root / LOCK) is not None:
        raise ValueError(f'Migration marker exists: {root / LOCK}; check for a migration in progress or recover offline')
    data = root / 'data'
    data_info = entry(data)
    if data_info is not None:
        directory(data, data_info)
    filesystem = (data_info or root.lstat()).st_dev
    moves = []
    unchanged = []
    for name in DIRECTORIES:
        source, target = root / name, data / name
        before, after = entry(source), entry(target)
        if before is not None and after is not None:
            raise ValueError(f'Conflict: both {source} and {target} exist; refusing to merge or replace')
        if before is not None:
            directory(source, before)
            if before.st_dev != filesystem:
                raise ValueError(f'Rename would cross filesystems: {source} -> {target}')
            moves.append((source, target, before))
        elif after is not None:
            directory(target, after)
            unchanged.append((name, 'already at destination'))
        else:
            unchanged.append((name, 'absent at both paths'))
    for source, _, _ in moves:
        check_tree(source, filesystem)
    return data_info, moves, unchanged


def check_windows_processes():
    """Conservative local, system-wide process-name check (not a service lock)."""
    if os.name != 'nt':
        raise ValueError('--check-windows-processes requires Windows; use --confirm-stopped after verifying shutdown')
    from ctypes import wintypes

    class ProcessEntry(ctypes.Structure):
        _fields_ = [('size', wintypes.DWORD), ('usage', wintypes.DWORD), ('pid', wintypes.DWORD),
                    ('heap', ctypes.c_size_t), ('module', wintypes.DWORD), ('threads', wintypes.DWORD),
                    ('parent', wintypes.DWORD), ('priority', wintypes.LONG), ('flags', wintypes.DWORD),
                    ('image', wintypes.WCHAR * 260)]

    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    snapshot, first, next_ = kernel.CreateToolhelp32Snapshot, kernel.Process32FirstW, kernel.Process32NextW
    snapshot.argtypes, snapshot.restype = (wintypes.DWORD, wintypes.DWORD), wintypes.HANDLE
    for func in (first, next_):
        func.argtypes, func.restype = (wintypes.HANDLE, ctypes.POINTER(ProcessEntry)), wintypes.BOOL
    kernel.CloseHandle.argtypes, kernel.CloseHandle.restype = (wintypes.HANDLE,), wintypes.BOOL
    handle = snapshot(0x00000002, 0)  # TH32CS_SNAPPROCESS
    if handle in (None, ctypes.c_void_p(-1).value):
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        item = ProcessEntry()
        item.size = ctypes.sizeof(item)
        if not first(handle, ctypes.byref(item)):
            raise ctypes.WinError(ctypes.get_last_error())
        while True:
            if item.image.casefold() in {'xs.exe', 'xsw.exe', 'xserver.exe', 'xadmin.exe'}:
                raise ValueError(f'{item.image} is running (PID {item.pid}); stop xAdmin before migration')
            if not next_(handle, ctypes.byref(item)):
                error = ctypes.get_last_error()
                if error != 18:  # ERROR_NO_MORE_FILES
                    raise ctypes.WinError(error)
                break
    finally:
        kernel.CloseHandle(handle)


def exclusive_rename():
    if os.name == 'nt':
        # Windows os.rename fails if the destination already exists. No copying.
        return os.rename
    if sys.platform.startswith('linux'):
        try:
            renameat2 = ctypes.CDLL(None, use_errno=True).renameat2
        except AttributeError:
            pass
        else:
            renameat2.argtypes = (ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint)
            renameat2.restype = ctypes.c_int

            def rename(source, target):
                # Plain POSIX rename can overwrite an empty destination directory.
                if renameat2(-100, os.fsencode(source), -100, os.fsencode(target), 1):  # AT_FDCWD, RENAME_NOREPLACE
                    code = ctypes.get_errno()
                    raise OSError(code, f'{os.strerror(code)}: {source} -> {target}')

            return rename
    raise ValueError('This platform does not provide a supported no-replace directory rename')


def check_parent(root, root_info, data_info):
    site_root(root)
    if not same_directory(entry(root), root_info) or not same_directory(entry(root / 'data'), data_info):
        raise ValueError('The application root or data directory changed since the migration began')


def rollback(root, root_info, data_info, attempted, rename):
    restored = True
    for source, target, original in reversed(attempted):
        try:
            check_parent(root, root_info, data_info)
            before, after = entry(source), entry(target)
            if same_directory(before, original):
                # The attempted rename failed before moving this directory.
                continue
            if before is not None or not same_directory(after, original):
                raise ValueError('source is occupied or destination is no longer the original directory')
            rename(target, source)
            print(f'Restored {source}', file=sys.stderr)
        except (OSError, ValueError, KeyboardInterrupt) as error:
            print(f'Could not restore {target} -> {source}: {error}', file=sys.stderr)
            restored = False
    return restored


def apply(root, data_info, moves):
    rename = exclusive_rename()
    root_info = site_root(root).lstat()
    marker, data = root / LOCK, root / 'data'
    marker.mkdir()  # Serialize two copies of this tool; never take over a stale marker.
    marker_info = directory(marker, entry(marker))
    keep_marker = False
    created_data = False
    attempted = []
    try:
        if data_info is None:
            data.mkdir()  # Refuse to adopt a new destination parent created after planning.
            created_data = True
            data_info = directory(data, entry(data))
        check_parent(root, root_info, data_info)
        # Revalidate the entire set before moving even the first directory.
        for source, target, original in moves:
            if not same_directory(entry(source), original) or entry(target) is not None:
                raise ValueError(f'The planned source or destination changed: {source} -> {target}')
        for source, target, original in moves:
            check_parent(root, root_info, data_info)
            if not same_directory(entry(source), original) or entry(target) is not None:
                raise ValueError(f'The planned source or destination changed: {source} -> {target}')
            # Record before the syscall so Ctrl+C after a successful rename can be recovered.
            attempted.append((source, target, original))
            keep_marker = True  # Retain the marker if interrupted during recovery.
            rename(source, target)
            print(f'Moved {source} -> {target}', flush=True)
        check_parent(root, root_info, data_info)
        for source, target, original in moves:
            if not same_directory(entry(target), original):
                raise ValueError(f'Cannot verify the moved directory: {target}')
        for name in DIRECTORIES:
            if entry(root / name) is not None:
                raise ValueError(f'Legacy path appeared during migration: {root / name}')
        keep_marker = False
    except (OSError, ValueError, KeyboardInterrupt):
        if attempted:
            print('Move failed; attempting one rollback in reverse order.', file=sys.stderr)
            keep_marker = not rollback(root, root_info, data_info, attempted, rename)
        if created_data and not keep_marker:
            try:
                check_parent(root, root_info, data_info)
                data.rmdir()  # Only our new, empty parent; never delete any data.
            except (OSError, ValueError, KeyboardInterrupt) as error:
                print(f'Left {data} in place: {error}', file=sys.stderr)
        if keep_marker:
            print(f'Rollback incomplete; keep the site stopped. Inspect both paths and backups before clearing {marker}.',
                  file=sys.stderr)
        elif attempted:
            print('Rollback finished; original directories are back in place.', file=sys.stderr)
        raise
    finally:
        if not keep_marker:
            if not same_directory(entry(root), root_info) or not same_directory(entry(marker), marker_info):
                raise ValueError(f'Root or migration marker changed; do not start the server before checking {marker}')
            try:
                marker.rmdir()
            except OSError as error:
                raise OSError(f'Could not remove migration marker {marker}: {error}; inspect the site before restarting') from error


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False,
                                     epilog='Stop xAdmin and all other data users, disable automatic restarts, and make a '
                                            'backup before applying. This tool never starts or stops a server.')
    parser.add_argument('--root', type=Path, default=Path('.'), help='application root containing xs.json (default: cwd)')
    parser.add_argument('--apply', action='store_true', help='move the planned directories; otherwise print only')
    guard = parser.add_mutually_exclusive_group()
    guard.add_argument('--confirm-stopped', action='store_true', help='confirm all processes that use the site are stopped')
    guard.add_argument('--check-windows-processes', action='store_true',
                       help='refuse if any local xs.exe, xsw.exe, xserver.exe or xadmin.exe is running; '
                            'you must still stop renamed/remote processes and prevent restarts')
    args = parser.parse_args(argv)
    if args.apply and not (args.confirm_stopped or args.check_windows_processes):
        parser.error('--apply requires --confirm-stopped or --check-windows-processes')
    try:
        root = site_root(args.root)
        data_info, moves, unchanged = plan(root)
        print(f'Application root: {root}')
        for source, target, _ in moves:
            print(f'Plan: {source} -> {target}')
        for name, status in unchanged:
            print(f'Skip {name}: {status}')
        print('Root install.lock and all other paths outside the five directories are left unchanged.')
        if args.check_windows_processes:
            check_windows_processes()
        if not args.apply:
            print('Dry run: no changes made.')
        elif not moves:
            print('Nothing to move.')
        else:
            apply(root, data_info, moves)
            print('Migration complete. Server not started; verify the result before starting xAdmin manually.')
    except (OSError, ValueError, KeyboardInterrupt) as error:
        print(f'Migration refused or failed: {error or "interrupted"}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
