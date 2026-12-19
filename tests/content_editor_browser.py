"""Local Chrome check. Requires Node, Playwright and CHROME_PATH or a standard Chrome install."""
import json
import subprocess
import os
import tempfile
from pathlib import Path
from mainline_recovery_e2e import server, spare_port
from content_store_e2e import stage
from smoke import USER, PASSWORD, client_hash, fixture, request


def main():
    port = spare_port()
    with tempfile.TemporaryDirectory(prefix='xa-browser-') as tmp:
        os.environ['XADMIN_TEST_RUNTIME_ROOT'] = tmp
        site = fixture(port)
        stage(site)
        (site / 'data/db/identity.json').write_text(json.dumps({'public_origin': f'http://127.0.0.1:{port}'}))
        with server(site, port):
            _, headers, _ = request(port, 'POST', '/admin/login', {'username': USER, 'password': client_hash(USER, PASSWORD)})
            session = headers['Set-Cookie'].split(';')[0].split('=', 1)
            subprocess.run(['node', str(Path(__file__).with_suffix('.js'))], check=True, timeout=100,
                           input=json.dumps([port, session, PASSWORD]), text=True)


if __name__ == '__main__':
    main()
