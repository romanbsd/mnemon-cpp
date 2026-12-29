#!/usr/bin/env python3
"""Loopback model provider for e2e_test.sh.

Usage: mock_provider.py PORT_FILE REQUEST_LOG

The first path segment picks the behavior, so one server covers every case:
point MNEMON_EMBED_ENDPOINT at http://127.0.0.1:<port>/<mode>. Request bodies are
appended to REQUEST_LOG, one JSON object per line.
"""
import http.server
import json
import os
import sys
import time

port_file, request_log = sys.argv[1:3]

EMBEDDING = {"embeddings": [[1, 0]], "data": [{"embedding": [1, 0]}]}
REPLIES = {
    "ok": (200, EMBEDDING),
    "missing": (404, {"error": "private-provider-echo"}),
    "empty": (200, {"embeddings": [[]], "data": [{"embedding": []}]}),
}


def judge(request, mode):
    """Rates memories that mention a ferry as relevant; calls every candidate superseded."""
    answers = {}
    for name, question in request["questions"].items():
        if question["type"] == "choice":
            answers[name] = {"type": "choice", "choice": "supersedes", "probabilities": {"supersedes": 0.87654}}
        else:
            relevant = "ferry" in request["state"]["memories"][name]
            answers[name] = {"type": "noul", "noul": 0.91234 if relevant else 0.4996}
        if mode == "judge-bad":
            answers[name] = {"type": question["type"], "noul": 1.5, "choice": "private-provider-echo"}
    return {"answers": answers}


class Handler(http.server.BaseHTTPRequestHandler):
    def reply(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        if self.path.split("/")[1] == "slow":
            self.reply(404, {})  # no model discovery, like Voyage AI
            return
        self.reply(200, {"models": [], "data": []})

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        mode = self.path.split("/")[1]
        with open(request_log, "a") as log:
            log.write(json.dumps({"path": self.path, "body": body}) + "\n")
        if mode == "slow":
            time.sleep(2.5)  # longer than the discovery timeout
            mode = "ok"
        if mode == "extract":
            names = ["Jane Rivera", "Acme Foundation", "Invented Inc"]
            answer = {"answers": {"entities": {"type": "list", "value": names}}}
            self.reply(200, {"success": True, "result": answer})
            return
        if mode.startswith("judge"):
            self.reply(200, judge(body, mode))
            return
        self.reply(*REPLIES[mode])

    def log_message(self, *args):
        pass


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
with open(port_file + ".tmp", "w") as f:
    f.write(str(server.server_port))
os.replace(port_file + ".tmp", port_file)
server.serve_forever()
