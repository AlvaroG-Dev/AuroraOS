#!/usr/bin/env python3
"""Servidor de ficheros con HTTP Range (como GitHub Releases), para las pruebas de aurora-update.
Uso: range_server.py DIR PUERTO [REGISTRO]   REGISTRO: una linea "ruta bytes" por respuesta.
Con NORANGE=1 ignora Range (responde el fichero entero)."""
import os
import re
import sys
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

raiz, puerto = os.path.abspath(sys.argv[1]), int(sys.argv[2])
registro = open(sys.argv[3], "a", buffering=1) if len(sys.argv) > 3 else None


class H(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        ruta = urllib.parse.unquote(self.path.split("?")[0])
        f = os.path.abspath(raiz + ruta)
        if not f.startswith(raiz + "/") or not os.path.isfile(f):
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        n, a, b = os.path.getsize(f), 0, None
        m = re.match(r"bytes=(\d+)-(\d+)$", self.headers.get("Range", ""))
        if m and not os.environ.get("NORANGE"):
            a, b = int(m[1]), min(int(m[2]), n - 1)
            self.send_response(206)
            self.send_header("Content-Range", "bytes %d-%d/%d" % (a, b, n))
        else:
            self.send_response(200)
            b = n - 1
        self.send_header("Content-Length", str(b - a + 1))
        self.end_headers()
        if registro:
            registro.write("%s %d\n" % (ruta, b - a + 1))
        with open(f, "rb") as fh:
            fh.seek(a)
            left = b - a + 1
            try:
                while left > 0:
                    d = fh.read(min(left, 1 << 18))
                    self.wfile.write(d)
                    left -= len(d)
            except ConnectionError:    # el cliente ha cortado
                self.close_connection = True

    def log_message(self, *a):
        pass


ThreadingHTTPServer(("", puerto), H).serve_forever()
