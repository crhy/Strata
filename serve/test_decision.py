"""serve/test_decision.py - /v1/decision: one typed JSON answer per context, one shared schema (mock engine, no GPU).

The endpoint answers every context with one JSON object shaped by the request's schema (a form of fields with
options, or a JSON Schema), validated per context and returned in the order of the contexts.  These tests pin the
order, the typed checks, the per-context failure report (never a retry), the request limits and the sampling the
decisions ride on.

    python -m unittest serve.test_decision -v
"""
from __future__ import annotations

import json
import sys
import unittest
import urllib.error
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from serve import decision as decision_api  # noqa: E402
from serve.frontend import ChatTemplate  # noqa: E402
from serve.server import ByteTokenizer, MockEngine, Service, serve  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
FORM = {"fields": [{"name": "sentiment", "type": "string", "options": ["positive", "negative"]}]}


class Decision(unittest.TestCase):
    def setUp(self):
        self.tok = ByteTokenizer()
        self.httpd = None

    def tearDown(self):
        if self.httpd is not None:
            self.httpd.shutdown()
            self.httpd.server_close()

    def decide(self, script, body):
        engine = MockEngine(self.tok, script, max_context=8192)
        svc = Service(engine, self.tok, ChatTemplate(ROOT / "serve/chat_template.jinja"))
        self.httpd = serve(svc, port=0)
        req = urllib.request.Request(f"http://127.0.0.1:{self.httpd.server_address[1]}/v1/decision",
                                     data=json.dumps(body).encode(), headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=30) as r:
                return r.status, json.loads(r.read())
        except urllib.error.HTTPError as e:
            with e:
                return e.code, json.loads(e.read())

    def test_contexts_answered_in_order(self):
        status, body = self.decide(['{"sentiment": "positive"}', '{"sentiment": "negative"}'],
                                   {"contexts": ["loved it", "hated it"], "instructions": "Classify the review.",
                                    "schema": FORM})
        self.assertEqual(status, 200)
        self.assertEqual([r["answer"] for r in body["results"]], [{"sentiment": "positive"}, {"sentiment": "negative"}])
        self.assertTrue(all(r["valid"] for r in body["results"]))

    def test_prompt_carries_the_shared_schema(self):
        engine = MockEngine(self.tok, '{"sentiment": "positive"}', max_context=8192)
        svc = Service(engine, self.tok, ChatTemplate(ROOT / "serve/chat_template.jinja"))
        self.httpd = serve(svc, port=0)
        req = urllib.request.Request(f"http://127.0.0.1:{self.httpd.server_address[1]}/v1/decision",
                                     data=json.dumps({"contexts": ["loved it"], "schema": FORM}).encode(),
                                     headers={"Content-Type": "application/json"})
        with urllib.request.urlopen(req, timeout=30) as r:
            r.read()
        prompt = self.tok.decode(engine.last_prompt)
        self.assertIn("loved it", prompt)
        self.assertIn("sentiment", prompt)
        self.assertIn("positive", prompt)

    def test_a_bad_answer_is_reported_per_context(self):
        status, body = self.decide(["I think it is positive"], {"contexts": ["loved it"], "schema": FORM})
        self.assertEqual(status, 200)
        result = body["results"][0]
        self.assertFalse(result["valid"])
        self.assertIsNone(result["answer"])
        self.assertIn("valid JSON", result["error"])

    def test_form_fields_are_checked(self):
        scripts = ['{"mood": "positive"}', '{"sentiment": "great"}', '{"sentiment": 3}']
        status, body = self.decide(scripts, {"contexts": ["a", "b", "c"], "schema": FORM})
        self.assertEqual(status, 200)
        errors = [r["error"] for r in body["results"]]
        self.assertIn('field "sentiment" is missing', errors[0])
        self.assertIn("not one of the options", errors[1])
        self.assertIn("must be a string", errors[2])

    def test_json_schema_answers(self):
        schema = {"type": "object", "properties": {"score": {"type": "number"}}, "required": ["score"]}
        status, body = self.decide('{"score": 3}', {"contexts": ["good"], "schema": schema})
        self.assertEqual(status, 200)
        self.assertTrue(body["results"][0]["valid"])
        status, body = self.decide('"score"', {"contexts": ["good"], "schema": schema})
        self.assertEqual(status, 200)
        self.assertFalse(body["results"][0]["valid"])

    def test_request_limits(self):
        for body, want in [({"contexts": [], "schema": FORM}, "non-empty"),
                           ({"contexts": ["x"] * 257, "schema": FORM}, "256"),
                           ({"contexts": ["x"]}, "schema"),
                           ({"contexts": [1], "schema": FORM}, "strings"),
                           ({"contexts": ["x"], "schema": FORM, "temperature": True}, "temperature"),
                           ({"contexts": ["x"], "schema": FORM, "max_tokens": "x"}, "max_tokens")]:
            status, body_out = self.decide("{}", body)
            self.assertEqual(status, 400, (body, body_out))
            self.assertIn(want, body_out["error"]["message"])

    def test_decisions_are_one_shot_greedy(self):
        plan = decision_api.plan({"contexts": ["x"], "schema": FORM})
        self.assertEqual(plan["sampling"], {"temperature": 0.0, "strata_checkpoint": False})
        plan = decision_api.plan({"contexts": ["x"], "schema": FORM, "temperature": 0.7, "max_tokens": 64})
        self.assertEqual(plan["sampling"]["temperature"], 0.7)
        self.assertEqual(plan["max_new"], 64)


if __name__ == "__main__":
    unittest.main()