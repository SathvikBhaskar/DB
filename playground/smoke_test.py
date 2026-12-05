"""Exercise the app's real HTTP entry point with a built Ignis binary."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import unittest
from urllib.error import HTTPError
from urllib.request import Request, urlopen


class WebSmokeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        remote = os.environ.get("IGNIS_PLAYGROUND_URL")
        if remote:
            cls.url = remote.rstrip("/")
            return
        server = Path(__file__).with_name("server.py")
        cls.process = subprocess.Popen(
            [sys.executable, server],
            env={**os.environ, "HOST": "127.0.0.1", "PORT": "0"},
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
        )
        cls.addClassCleanup(cls.stop)
        ready = cls.process.stdout.readline()
        port = re.search(r"port (\d+)", ready)
        if not port:
            raise RuntimeError("Playground server failed to start. Check IGNIS_BINARY.")
        cls.url = "http://127.0.0.1:" + port[1]

    @classmethod
    def stop(cls):
        cls.process.terminate()
        try:
            cls.process.communicate(timeout=8)
        except subprocess.TimeoutExpired:
            cls.process.kill()
            cls.process.communicate()

    def api(self, route, body, token=None, headers=None):
        request = Request(self.url + "/api/" + route,
                          data=json.dumps(body).encode(),
                          headers={"Content-Type": "application/json", **(headers or {})})
        if token:
            request.add_header("Authorization", "Bearer " + token)
        try:
            with urlopen(request, timeout=10) as response:
                return response.status, json.load(response)
        except HTTPError as e:
            with e:
                return e.code, json.load(e)

    def new(self):
        status, body = self.api("session", {})
        self.assertEqual(status, 200)
        self.addCleanup(self.api, "end", {}, body["session"])
        return body["session"]

    def cmd(self, token, operation, key="planet", value="Saturn"):
        return self.api("command", {"operation": operation, "key": key, "value": value}, token)

    def test_page_and_health(self):
        for path, expected in (("/", b"Ignis Playground"), ("/app.js", b"/api/recovery"),
                               ("/app.css", b"color-scheme"), ("/healthz", b'"ok"')):
            with urlopen(self.url + path, timeout=5) as response:
                self.assertEqual(response.status, 200)
                self.assertIn(expected, response.read())

    def test_writes_and_deletes_survive_reopen(self):
        token = self.new()
        self.assertEqual(self.cmd(token, "put")[0], 200)
        self.assertEqual(self.cmd(token, "get")[1]["value"], "Saturn")
        self.assertEqual(self.cmd(token, "put", value="Jupiter")[0], 200)
        self.assertEqual(self.cmd(token, "flush")[0], 200)
        self.assertEqual(self.cmd(token, "get")[1]["value"], "Jupiter")
        self.assertEqual(self.cmd(token, "delete")[0], 200)
        self.assertIs(self.cmd(token, "get")[1]["found"], False)

    def test_session_isolation_end_and_walkthrough(self):
        first, second = self.new(), self.new()
        self.assertNotEqual(first, second)
        self.assertEqual(self.cmd(first, "put", value="Śaturn 🪐")[0], 200)
        self.assertIs(self.cmd(second, "get")[1]["found"], False)
        status, result = self.api("recovery", {}, first)
        self.assertEqual(status, 200)
        self.assertEqual([step.get("value") for step in result["steps"]], ["Saturn", "Jupiter", None])
        self.assertIs(result["steps"][-1]["found"], False)
        self.assertEqual(self.cmd(first, "get")[1]["value"], "Śaturn 🪐")
        self.assertEqual(self.api("end", {}, first)[0], 200)
        self.assertEqual(self.cmd(first, "get")[0], 410)
        self.assertEqual(self.cmd(second, "get")[0], 200)

    def test_request_limits_and_input_validation(self):
        token = self.new()
        self.assertEqual(self.cmd(None, "get")[0], 401)
        self.assertEqual(self.cmd(token, "put", value="a\nb")[0], 400)
        self.assertEqual(self.cmd(token, "put", value="a" * 257)[0], 400)
        self.assertEqual(self.cmd(token, "put", value="a" * 3000)[0], 413)
        self.assertEqual(self.api("session", {}, headers={"Sec-Fetch-Site": "cross-site"})[0], 403)

    def test_recovery_uses_command_budget(self):
        token = self.new()
        for _ in range(11):
            self.assertEqual(self.api("recovery", {}, token)[0], 200)
        status, result = self.cmd(token, "get")
        self.assertEqual(status, 200)
        self.assertEqual(result["remaining"], 2)
        self.assertEqual(self.api("recovery", {}, token)[0], 429)


if __name__ == "__main__":
    unittest.main()
