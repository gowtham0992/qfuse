#!/usr/bin/env python3
"""Start or stop a synthetic S3 service for the s3fs port's tests.

It keeps objects in memory, speaks the part of the S3 REST API that s3fs
uses (path-style requests) and checks every request's AWS Signature Version 4
against a key pair generated here. Nothing leaves the container: it listens
on loopback port 2223, the port the QNX guests can reach, so it cannot run at
the same time as the SFTP fixtures.

  setup-s3-test.py            start (replacing a running one)
  setup-s3-test.py --stop     stop
  setup-s3-test.py --serve    run in the foreground (used by start)

  setup-s3-test.py --verify   check what tests/test_s3fs.c left in the bucket

Requests are logged to /home/qnx/s3-test/requests.log. A GET of an object whose
key contains "stall" is not answered for 30 seconds, which is how the test
makes the service stop responding for one object.
"""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qsl, quote, unquote, urlsplit
from xml.sax.saxutils import escape
import datetime
import hashlib
import hmac
import json
import os
import re
import secrets
import signal
import subprocess
import sys
import threading
import time

ROOT = Path('/home/qnx/s3-test')
PORT = 2223
BUCKET = 'qfuse-test'
REGION = 'us-east-1'
lock = threading.Lock()
objects = {}   # key -> {'data': bytes, 'meta': {header: value}, 'type': str, 'time': float}
uploads = {}   # upload id -> {'key': str, 'meta': dict, 'type': str, 'parts': {number: bytes}}
keys = {}


def http_date(when):
    return datetime.datetime.fromtimestamp(when, datetime.timezone.utc).strftime('%a, %d %b %Y %H:%M:%S GMT')


def iso_date(when):
    return datetime.datetime.fromtimestamp(when, datetime.timezone.utc).strftime('%Y-%m-%dT%H:%M:%S.000Z')


def etag(data):
    return '"' + hashlib.md5(data).hexdigest() + '"'


def sign(key, text):
    return hmac.new(key, text.encode(), hashlib.sha256).digest()


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    server_version = 'qfuse-s3-fixture'

    def log_message(self, form, *arguments):
        with lock, open(ROOT/'requests.log', 'a') as log:
            log.write(self.command + ' ' + self.path + ' -> ' + (form % arguments).split('" ')[-1] + '\n')

    def reply(self, status, body=b'', headers=None, kind='application/xml'):
        self.send_response(status)
        for name, value in (headers or {}).items():
            self.send_header(name, value)
        if 'Content-Length' not in (headers or {}):
            self.send_header('Content-Length', str(len(body)))
        if body or kind != 'application/xml':
            self.send_header('Content-Type', kind)
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(body)

    def error(self, status, code, message=''):
        body = ('<?xml version="1.0" encoding="UTF-8"?><Error><Code>%s</Code><Message>%s</Message>'
                '<Resource>%s</Resource></Error>' % (code, escape(message), escape(self.path))).encode()
        self.reply(status, body)

    def signed(self, body):
        """AWS Signature Version 4, as in the S3 API reference."""
        found = re.match(r'AWS4-HMAC-SHA256 Credential=([^/]+)/(\d{8})/([^/]+)/s3/aws4_request, ?'
                         r'SignedHeaders=([^,]+), ?Signature=([0-9a-f]{64})$',
                         self.headers.get('Authorization', ''))
        if not found or found.group(1) != keys['access']:
            return False
        _, day, region, names, given = found.groups()
        parts = urlsplit(self.path)
        query = '&'.join(sorted(quote(k, safe='-_.~') + '=' + quote(v, safe='-_.~')
                                for k, v in parse_qsl(parts.query, keep_blank_values=True)))
        canonical_headers = ''.join(name + ':' + ' '.join((self.headers.get(name) or '').split()) + '\n'
                                    for name in names.split(';'))
        payload = self.headers.get('x-amz-content-sha256') or hashlib.sha256(body).hexdigest()
        if payload != 'UNSIGNED-PAYLOAD' and payload != hashlib.sha256(body).hexdigest():
            return False
        request = '\n'.join([self.command, quote(unquote(parts.path), safe='/-_.~'), query,
                             canonical_headers, names, payload])
        scope = day + '/' + region + '/s3/aws4_request'
        to_sign = '\n'.join(['AWS4-HMAC-SHA256', self.headers.get('x-amz-date', ''), scope,
                             hashlib.sha256(request.encode()).hexdigest()])
        key = sign(sign(sign(sign(('AWS4' + keys['secret']).encode(), day), region), 's3'), 'aws4_request')
        return hmac.compare_digest(hmac.new(key, to_sign.encode(), hashlib.sha256).hexdigest(), given)

    def meta(self):
        return {name.lower(): value for name, value in self.headers.items()
                if name.lower().startswith('x-amz-meta-')}

    def object_headers(self, item, length=None):
        headers = {'ETag': etag(item['data']), 'Last-Modified': http_date(item['time']),
                   'Content-Length': str(len(item['data']) if length is None else length),
                   'Accept-Ranges': 'bytes'}
        headers.update(item['meta'])
        return headers

    def handle_request(self):
        length = int(self.headers.get('Content-Length') or 0)
        body = self.rfile.read(length) if length else b''
        if not self.signed(body):
            return self.error(403, 'SignatureDoesNotMatch', 'The request signature does not match.')
        parts = urlsplit(self.path)
        query = dict(parse_qsl(parts.query, keep_blank_values=True))
        path = unquote(parts.path)
        if not (path == '/' + BUCKET or path.startswith('/' + BUCKET + '/')):
            return self.error(404, 'NoSuchBucket', 'The specified bucket does not exist.')
        key = path[len(BUCKET) + 2:]
        if not key:
            if self.command in ('GET', 'HEAD'):
                return self.list_bucket(query)
            return self.error(405, 'MethodNotAllowed')
        if 'stall' in key and self.command == 'GET':
            time.sleep(30)
        getattr(self, 'object_' + self.command.lower())(key, query, body)

    do_GET = do_HEAD = do_PUT = do_DELETE = do_POST = handle_request

    def list_bucket(self, query):
        prefix, delimiter = query.get('prefix', ''), query.get('delimiter', '')
        with lock:
            names = sorted(name for name in objects if name.startswith(prefix))
            contents, common = [], []
            for name in names:
                rest = name[len(prefix):]
                if delimiter and delimiter in rest:
                    folded = prefix + rest.split(delimiter)[0] + delimiter
                    if folded not in common:
                        common.append(folded)
                else:
                    item = objects[name]
                    contents.append('<Contents><Key>%s</Key><LastModified>%s</LastModified><ETag>%s</ETag>'
                                    '<Size>%d</Size><StorageClass>STANDARD</StorageClass></Contents>'
                                    % (escape(name), iso_date(item['time']), escape(etag(item['data'])),
                                       len(item['data'])))
        limit = int(query.get('max-keys', '1000'))
        shown = contents[:limit]
        body = ('<?xml version="1.0" encoding="UTF-8"?>'
                '<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/"><Name>%s</Name>'
                '<Prefix>%s</Prefix><KeyCount>%d</KeyCount><MaxKeys>%d</MaxKeys><Delimiter>%s</Delimiter>'
                '<IsTruncated>false</IsTruncated>%s%s</ListBucketResult>'
                % (BUCKET, escape(prefix), len(shown) + len(common), limit, escape(delimiter), ''.join(shown),
                   ''.join('<CommonPrefixes><Prefix>%s</Prefix></CommonPrefixes>' % escape(c) for c in common)))
        self.reply(200, body.encode())

    def object_head(self, key, query, body):
        with lock:
            item = objects.get(key)
        if not item:
            return self.error(404, 'NoSuchKey')
        self.reply(200, b'', self.object_headers(item), item['type'])

    def object_get(self, key, query, body):
        with lock:
            item = objects.get(key)
        if not item:
            return self.error(404, 'NoSuchKey', 'The specified key does not exist.')
        data = item['data']
        wanted = re.match(r'bytes=(\d+)-(\d*)$', self.headers.get('Range', ''))
        if not wanted:
            return self.reply(200, data, self.object_headers(item), item['type'])
        first = int(wanted.group(1))
        last = min(int(wanted.group(2)) if wanted.group(2) else len(data) - 1, len(data) - 1)
        if first >= len(data):
            return self.error(416, 'InvalidRange')
        headers = self.object_headers(item, last - first + 1)
        headers['Content-Range'] = 'bytes %d-%d/%d' % (first, last, len(data))
        self.reply(206, data[first:last + 1], headers, item['type'])

    def copy_source(self):
        source = unquote(self.headers['x-amz-copy-source']).lstrip('/')
        if not source.startswith(BUCKET + '/'):
            return None
        with lock:
            item = objects.get(source[len(BUCKET) + 1:])
        if not item:
            return None
        data = item['data']
        wanted = re.match(r'bytes=(\d+)-(\d+)$', self.headers.get('x-amz-copy-source-range', ''))
        if wanted:
            data = data[int(wanted.group(1)):int(wanted.group(2)) + 1]
        return item, data

    def object_put(self, key, query, body):
        copied = None
        if 'x-amz-copy-source' in self.headers:
            copied = self.copy_source()
            if not copied:
                return self.error(404, 'NoSuchKey', 'The copy source does not exist.')
        if 'uploadId' in query:
            with lock:
                upload = uploads.get(query['uploadId'])
                if not upload:
                    return self.error(404, 'NoSuchUpload')
                data = copied[1] if copied else body
                upload['parts'][int(query['partNumber'])] = data
            if copied:
                return self.reply(200, ('<CopyPartResult><ETag>%s</ETag><LastModified>%s</LastModified>'
                                        '</CopyPartResult>' % (escape(etag(data)), iso_date(time.time()))).encode())
            return self.reply(200, b'', {'ETag': etag(data)})
        now = time.time()
        if copied:
            source, data = copied
            replace = self.headers.get('x-amz-metadata-directive', 'COPY').upper() == 'REPLACE'
            item = {'data': data, 'time': now,
                    'meta': self.meta() if replace else dict(source['meta']),
                    'type': self.headers.get('Content-Type', source['type']) if replace else source['type']}
        else:
            item = {'data': body, 'time': now, 'meta': self.meta(),
                    'type': self.headers.get('Content-Type', 'binary/octet-stream')}
        with lock:
            objects[key] = item
        if copied:
            return self.reply(200, ('<CopyObjectResult><ETag>%s</ETag><LastModified>%s</LastModified>'
                                    '</CopyObjectResult>' % (escape(etag(item['data'])), iso_date(now))).encode())
        self.reply(200, b'', {'ETag': etag(body)})

    def object_delete(self, key, query, body):
        with lock:
            if 'uploadId' in query:
                uploads.pop(query['uploadId'], None)
            else:
                objects.pop(key, None)
        self.reply(204)

    def object_post(self, key, query, body):
        if 'uploads' in query:
            upload = secrets.token_hex(16)
            with lock:
                uploads[upload] = {'key': key, 'meta': self.meta(), 'parts': {},
                                   'type': self.headers.get('Content-Type', 'binary/octet-stream')}
            return self.reply(200, ('<InitiateMultipartUploadResult><Bucket>%s</Bucket><Key>%s</Key>'
                                    '<UploadId>%s</UploadId></InitiateMultipartUploadResult>'
                                    % (BUCKET, escape(key), upload)).encode())
        if 'uploadId' in query:
            with lock:
                upload = uploads.pop(query['uploadId'], None)
                if not upload:
                    return self.error(404, 'NoSuchUpload')
                numbers = [int(n) for n in re.findall(r'<PartNumber>(\d+)</PartNumber>', body.decode())]
                data = b''.join(upload['parts'][n] for n in numbers)
                objects[key] = {'data': data, 'meta': upload['meta'], 'type': upload['type'],
                                'time': time.time()}
            return self.reply(200, ('<CompleteMultipartUploadResult><Bucket>%s</Bucket><Key>%s</Key>'
                                    '<ETag>%s</ETag></CompleteMultipartUploadResult>'
                                    % (BUCKET, escape(key), escape(etag(data)))).encode())
        self.error(400, 'InvalidRequest')


def digest_endpoint():
    """Writes what the bucket holds, for the tests to compare with what QNX wrote."""
    while True:
        time.sleep(0.5)
        with lock:
            listing = {name: {'size': len(item['data']), 'sha256': hashlib.sha256(item['data']).hexdigest(),
                              'mode': item['meta'].get('x-amz-meta-mode', '')}
                       for name, item in objects.items()}
        temporary = ROOT/'bucket.json.new'
        temporary.write_text(json.dumps(listing, indent=1, sort_keys=True))
        temporary.replace(ROOT/'bucket.json')


def pattern(size):
    """The bytes tests/test_s3fs.c writes."""
    return bytes(((i * 31 + 7 + (i >> 8)) & 255) for i in range(size))


def verify():
    held = json.loads((ROOT/'bucket.json').read_text())
    failures = 0
    for name, size, mode in (('kept/data.bin', 200037, None), ('kept/big.bin', 12 * 1024 * 1024, None),
                             ('kept/moved', 300, 0o600)):
        item = held.get(name)
        same = bool(item) and item['size'] == size and item['sha256'] == hashlib.sha256(pattern(size)).hexdigest()
        if mode is not None:
            same = same and item['mode'] and int(item['mode']) & 0o777 == mode
        failures += not same
        print(('PASS' if same else 'FAIL') + ' the service holds %s: %d bytes with the expected SHA-256%s'
              % (name, size, '' if mode is None else ' and mode %04o' % mode))
    gone = not any(name.startswith('scratch') for name in held)
    failures += not gone
    print(('PASS' if gone else 'FAIL') + ' nothing is left under scratch/')
    log = (ROOT/'requests.log').read_text().splitlines()
    refused = sum(1 for line in log if line.endswith('403 -'))
    print('INFO %d requests, %d refused for a bad signature, %d multipart parts'
          % (len(log), refused, sum(1 for line in log if 'partNumber=' in line)))
    ok = refused == 0
    failures += not ok
    print(('PASS' if ok else 'FAIL') + ' every request carried a valid AWS Signature Version 4')
    sys.exit(1 if failures else 0)


def stop():
    pid_file = ROOT/'pid'
    if pid_file.exists():
        try:
            os.kill(int(pid_file.read_text()), signal.SIGTERM)
        except (ProcessLookupError, ValueError):
            pass
        pid_file.unlink()


def main():
    ROOT.mkdir(mode=0o700, exist_ok=True)
    if '--verify' in sys.argv:
        verify()
    if '--stop' in sys.argv:
        stop()
        print('Stopped the synthetic S3 service.')
        return
    if '--serve' in sys.argv:
        keys.update(json.loads((ROOT/'keys.json').read_text()))
        (ROOT/'pid').write_text(str(os.getpid()))
        threading.Thread(target=digest_endpoint, daemon=True).start()
        ThreadingHTTPServer(('127.0.0.1', PORT), Handler).serve_forever()
        return
    stop()
    time.sleep(0.3)
    # A fresh synthetic key pair each start.
    pair = {'access': 'QFUSE' + secrets.token_hex(8).upper(), 'secret': secrets.token_urlsafe(30)}
    (ROOT/'keys.json').write_text(json.dumps(pair))
    (ROOT/'keys.json').chmod(0o600)
    (ROOT/'passwd-s3fs').write_text(pair['access'] + ':' + pair['secret'] + '\n')
    (ROOT/'passwd-s3fs').chmod(0o600)
    for name in ('requests.log', 'bucket.json'):
        (ROOT/name).unlink(missing_ok=True)
    with open(ROOT/'server.log', 'w') as log:
        subprocess.Popen([sys.executable, __file__, '--serve'], stdout=log, stderr=log,
                         stdin=subprocess.DEVNULL, start_new_session=True)
    time.sleep(1)
    print('Started the synthetic S3 service on container loopback port %d, bucket %s.' % (PORT, BUCKET))


if __name__ == '__main__':
    main()
