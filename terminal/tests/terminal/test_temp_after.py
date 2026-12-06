"""q4t01: the config's think/answer temperatures.  With both set and an engine whose READY line says "temp_after",
a thinking request runs at think_temperature and carries the switch (the GEN key temp_after=ID:F, TEMP_AFTER_KEY):
the engine draws the reply's later tokens at answer_temperature once it emits </think>.  A request that does not
think runs at answer_temperature.  A request that names its own temperature keeps it; an engine without the switch
gets neither."""

import json
import unittest
import urllib.request
from pathlib import Path

from serve.frontend import ChatTemplate
from serve.server import ByteTokenizer, MockEngine, Service, StrataEngine, serve
from serve.server_parts.base import TEMP_AFTER_KEY


class ThinkTokenizer(ByteTokenizer):
    """ByteTokenizer with </think> as one special token: the real tokenizers have it, and the engine's switch needs
    the trigger to be a single token."""

    SPECIALS = ByteTokenizer.SPECIALS + ["</think>"]


class RecordingEngine(MockEngine):
    """MockEngine that keeps the sampling dict every pass was sent with."""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.passes = []

    def generate(self, ids, max_new, sampling, cancel, embeddings=None):
        self.passes.append(dict(sampling or {}))
        yield from super().generate(ids, max_new, sampling, cancel, embeddings=embeddings)


class TempAfterKeyStringTests(unittest.TestCase):
    """The key string sampling_keys builds from TEMP_AFTER_KEY, in each case."""

    def test_valid_tuple_builds_the_key(self):
        keys = StrataEngine.sampling_keys({"temperature": 0.9, TEMP_AFTER_KEY: (151665, 0.6)})
        self.assertIn("temperature=0.9", keys)
        self.assertIn("temp_after=151665:0.6", keys)

    def test_integer_answer_temperature_is_rendered_as_a_float(self):
        keys = StrataEngine.sampling_keys({TEMP_AFTER_KEY: (42, 1)})
        self.assertIn("temp_after=42:1.0", keys)

    def test_no_key_without_the_entry(self):
        self.assertNotIn("temp_after", StrataEngine.sampling_keys({"temperature": 0.9}))

    def test_malformed_entries_build_no_key(self):
        for bad in ((151665,), ("151665", 0.6), (True, 0.6), (-1, 0.6), (151665, -0.1),
                    (151665, float("nan")), (151665, float("inf")), (151665, "0.6"), [151665, 0.6]):
            with self.subTest(bad=bad):
                self.assertNotIn("temp_after", StrataEngine.sampling_keys({TEMP_AFTER_KEY: bad}))


class TempAfterWiringTests(unittest.TestCase):
    """The server's wiring: which temperature each pass runs at, and when the switch rides along."""

    def setUp(self):
        self.tok = ThinkTokenizer()
        self.think_end = self.tok.encode("</think>", parse_special=True)
        self.assertEqual(len(self.think_end), 1, "</think> must be one token for the switch")
        self.template = ChatTemplate(Path(__file__).resolve().parents[2] / "serve/chat_template.jinja")

    def service(self, script):
        engine = RecordingEngine(self.tok, script, max_context=4096)
        engine.can_temp_after = True
        svc = Service(engine, self.tok, self.template)
        svc.think_temperature = 0.9
        svc.answer_temperature = 0.6
        return svc, engine

    def ask(self, svc, extra=None):
        httpd = serve(svc, port=0)
        self.addCleanup(httpd.server_close)
        self.addCleanup(httpd.shutdown)
        url = f"http://127.0.0.1:{httpd.server_address[1]}"
        body = {"messages": [{"role": "user", "content": "Hi"}]}
        body.update(extra or {})
        request = urllib.request.Request(url + "/v1/chat/completions", method="POST",
                                         headers={"Content-Type": "application/json"},
                                         data=json.dumps(body).encode())
        with urllib.request.urlopen(request, timeout=10) as response:
            json.loads(response.read())

    def test_a_thinking_request_runs_at_the_think_temperature_and_carries_the_switch(self):
        svc, engine = self.service(["pondering."])
        self.ask(svc)
        self.assertEqual(len(engine.passes), 1)
        first = engine.passes[0]
        self.assertEqual(first["temperature"], 0.9)
        self.assertEqual(first[TEMP_AFTER_KEY], (self.think_end[0], 0.6))

    def test_a_request_that_does_not_think_runs_at_the_answer_temperature(self):
        svc, engine = self.service(["pondering."])
        self.ask(svc, {"chat_template_kwargs": {"enable_thinking": False}})
        self.assertEqual(len(engine.passes), 1)
        self.assertEqual(engine.passes[0]["temperature"], 0.6)

    def test_a_request_that_names_its_own_temperature_keeps_it(self):
        svc, engine = self.service(["pondering."])
        self.ask(svc, {"temperature": 0.3})
        self.assertEqual(len(engine.passes), 1)
        first = engine.passes[0]
        self.assertEqual(first["temperature"], 0.3)
        self.assertNotIn(TEMP_AFTER_KEY, first)

    def test_an_engine_without_the_switch_gets_neither(self):
        svc, engine = self.service(["pondering."])
        engine.can_temp_after = False
        self.ask(svc)
        self.assertEqual(len(engine.passes), 1)
        self.assertNotIn(TEMP_AFTER_KEY, engine.passes[0])

    def test_with_the_budget_reached_the_next_pass_runs_at_the_answer_temperature_without_the_switch(self):
        # the first pass thinks until reasoning_budget_tokens, the wrap-up closes the thinking (its </think> joins
        # raw_ids), and the second pass - the answer - runs at answer_temperature with no switch left to make
        svc, engine = self.service(["pondering."])
        self.ask(svc, {"reasoning_budget_tokens": 3})
        self.assertGreaterEqual(len(engine.passes), 2)
        second = engine.passes[1]
        self.assertEqual(second["temperature"], 0.6)
        self.assertNotIn(TEMP_AFTER_KEY, second)


if __name__ == "__main__":
    unittest.main()