"""Compare xs and xAdmin 404 responses in a disposable site."""
import shutil

from mainline_recovery_e2e import server, spare_port
from smoke import fixture, request


def main():
    port = spare_port()
    site = fixture(port, protected=True)
    try:
        body = (site / 'wwwroot/.errors/404.html').read_bytes()
        assert body
        with server(site, port, '/smoke-private-entry'):
            for method in ('GET', 'HEAD'):
                responses = [request(port, method, path) for path in (
                    '/shared-404-fixture-missing.html', '/admin', '/admin/login',
                )]
                for status, headers, data in responses:
                    assert status == 404, status
                    assert data == (body if method == 'GET' else b''), method
                    assert headers['Content-Type'] == 'text/html; charset=utf-8', headers
                    assert headers['Content-Length'] == str(len(body)), headers
                    assert headers['Cache-Control'] == 'no-cache', headers
                    assert 'Location' not in headers, headers
                assert responses[0][1] == responses[1][1] == responses[2][1], method
            assert request(port, 'GET', '/.errors/404.html')[0] == 403
            assert request(port, 'GET', '/css/other/status.css')[0] == 200
    finally:
        shutil.rmtree(site)
    print('PASS matching xs and xAdmin 404 status, headers and HTML for GET/HEAD')


if __name__ == '__main__':
    main()
