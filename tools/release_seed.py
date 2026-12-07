"""Create a disposable SQLite database from the reviewed installer seed."""

from contextlib import closing
import sqlite3


SEED_SQL = 'data/install/init.sql'

# The release seed may contain schema and built-in permissions/menus only.
SEED_DATA_TABLES = frozenset({
    'auth', 'authgroup', 'memberauth', 'memberauthgroup', 'membergroup',
    'menu', 'role', 'uris',
})


def seed_database(script, database=':memory:'):
    """Execute SQL bytes in a new database; fail closed on deployment data."""
    if database != ':memory:' and database.exists():
        raise ValueError('refusing to seed an existing database')
    with closing(sqlite3.connect(database)) as db:
        # No seed statement may attach an external database (including VACUUM INTO).
        def authorize(action, *_):
            return sqlite3.SQLITE_DENY if action == sqlite3.SQLITE_ATTACH else sqlite3.SQLITE_OK

        db.set_authorizer(authorize)
        db.executescript(script.decode('utf-8-sig'))
        db.execute('SELECT 1 FROM user LIMIT 0')  # The installer must be able to create its admin.
        for name, in db.execute("SELECT name FROM sqlite_master WHERE type='table'"):
            if not name.lower().startswith('sqlite_') and name.lower() not in SEED_DATA_TABLES:
                identifier = '"' + name.replace('"', '""') + '"'
                if db.execute(f'SELECT 1 FROM {identifier} LIMIT 1').fetchone():
                    raise ValueError(f'{SEED_SQL} contains unexpected seed rows in {name}')
        db.commit()
