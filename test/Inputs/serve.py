"""Runs a command against a local HTTP server (debug info download tests).

serve.py [--map SUFFIX=FILE]... -- COMMAND ARGS...
Serves FILE for GET paths that end in SUFFIX (else 404) on a free port of
127.0.0.1, runs the command with {PORT} in its arguments replaced, prints
its output and each requested path (as "GET /path" on stderr), and exits
with the command's status.
"""
import http.server
import subprocess
import sys
import threading

args = sys.argv[1:]
maps = []
while args and args[0] == "--map":
    suffix, path = args[1].split("=", 1)
    maps.append((suffix, path))
    args = args[2:]
assert args and args[0] == "--", "usage: serve.py [--map SUFFIX=FILE]... -- COMMAND"
args = args[1:]


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        sys.stderr.write("GET %s\n" % self.path)
        for suffix, path in maps:
            if self.path.endswith(suffix):
                data = open(path, "rb").read()
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
        self.send_response(404)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *a):
        pass


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
port = server.server_address[1]
threading.Thread(target=server.serve_forever, daemon=True).start()
cmd = [a.replace("{PORT}", str(port)) for a in args]
r = subprocess.run(cmd)
server.shutdown()
sys.exit(r.returncode)
