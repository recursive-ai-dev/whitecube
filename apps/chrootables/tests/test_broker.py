"""Broker-side request framing: protocol handshake and duplicate identifiers."""
import io
import json
import threading
import unittest

from chrootables import broker


class FakeStore:
    def __init__(self, delay=None):
        self.delay = delay
        self.event = threading.Event()

    def inventory(self):
        if self.delay:
            # Hold the first request until the duplicate has been read.
            self.delay.wait()
        return {"images": []}


class ProtocolTests(unittest.TestCase):
    def serve_lines(self, store, lines):
        incoming = io.StringIO("".join(json.dumps(line) + "\n" for line in lines))
        outgoing = io.StringIO()
        broker.serve(store, incoming, outgoing)
        return [json.loads(line) for line in outgoing.getvalue().splitlines()]

    def test_ready_includes_protocol_version(self):
        messages = self.serve_lines(FakeStore(), [])
        self.assertEqual(messages, [{"event": "ready", "writable": False, "v": 1}])

    def test_duplicate_active_id_is_rejected_while_first_is_in_flight(self):
        delay = threading.Event()
        store = FakeStore(delay=delay)
        results = {}

        def serve():
            for message in self.serve_lines(store, [
                    {"id": 1, "action": "inventory", "params": {}},
                    {"id": 1, "action": "inventory", "params": {}}]):
                if message.get("event") == "result":
                    results.setdefault(message["id"], []).append(message)

        thread = threading.Thread(target=serve)
        thread.start()
        # Give the helper time to read both lines before releasing the first.
        thread.join(timeout=0.5)
        delay.set()
        thread.join(timeout=5)
        self.assertFalse(thread.is_alive())
        replies = results[1]
        # The rejection is sent while the original request is still blocked.
        self.assertFalse(replies[0]["ok"])
        self.assertEqual(replies[0]["code"], "duplicate_request")
        self.assertTrue(replies[1]["ok"])

    def test_id_is_reusable_after_completion(self):
        store = FakeStore()
        messages = self.serve_lines(store, [
            {"id": 1, "action": "inventory", "params": {}},
            {"id": 1, "action": "inventory", "params": {}}])
        results = [message for message in messages if message.get("event") == "result"]
        self.assertEqual(len(results), 2)
        self.assertTrue(all(result["ok"] for result in results))


if __name__ == "__main__":
    unittest.main()
