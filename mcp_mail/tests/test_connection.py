"""Exercise real WebSocket callbacks using a local in-memory cloud peer."""
import json
from pathlib import Path
import tempfile
import time
import types
import unittest
from unittest.mock import patch

from mail_service import run, diagnostic


class ConnectionTests(unittest.TestCase):
    def test_cloud_discovers_and_calls_tools_without_logging_private_payloads(self):
        with tempfile.TemporaryDirectory() as folder:
            directory = Path(folder)
            contact_calls = []
            service = types.SimpleNamespace(directory=directory)
            def contacts():
                contact_calls.append(True)
                return [{'name': 'PRIVATE_CONTACT', 'email': 'private@example.com'}]
            service.contacts = contacts
            def unused(**kwargs): raise AssertionError('Unexpected mail operation')
            for name in ('save_draft','get_draft','show_draft','send_confirmed','cancel_draft','status'):
                setattr(service, name, unused)
            replies = []
            test = self

            class Peer:
                def __init__(self, endpoint, **callbacks):
                    self.callbacks = callbacks
                def send(self, message): replies.append(json.loads(message))
                def close(self): pass
                def run_forever(self, **kwargs):
                    self.callbacks['on_open'](self)
                    def request(identity, method, params=None):
                        self.callbacks['on_message'](self, json.dumps({
                            'jsonrpc':'2.0', 'id':identity, 'method':method, 'params':params or {}}))
                    request(1, 'initialize')
                    request(2, 'tools/list')
                    request(3, 'tools/call', {'name':'email.list_contacts'})
                    until = time.monotonic() + 3
                    while not any(r.get('id') == 3 for r in replies) and time.monotonic() < until:
                        time.sleep(.01)
                    test.assertEqual(contact_calls, [True])
                    test.assertEqual(len(replies[1]['result']['tools']), 7)
                    test.assertIn('private@example.com', json.dumps(replies[2]))
                    before = len(replies)
                    # A cloud error response must not cause a response loop.
                    self.callbacks['on_message'](self, json.dumps({
                        'jsonrpc':'2.0', 'id':99, 'error':{'code':-32600,'message':'PRIVATE_ERROR'}}))
                    test.assertEqual(len(replies), before)
                    self.callbacks['on_error'](self, ConnectionError('PRIVATE_CONNECTION_DETAIL'))
                    self.callbacks['on_close'](self, 1000, 'PRIVATE_CLOSE_REASON')
                    self.callbacks['on_open'](self)
                    state=json.loads((directory/'status.json').read_text(encoding='utf-8'))
                    test.assertEqual(state['last_error'], '')
                    raise KeyboardInterrupt

            websocket = types.SimpleNamespace(WebSocketApp=Peer, setdefaulttimeout=lambda _: None)
            with patch.dict('sys.modules', {'websocket':websocket}):
                with self.assertRaises(KeyboardInterrupt):
                    run(service, {'mcp_endpoint':'wss://secret.invalid/?token=PRIVATE_TOKEN',
                                  'smtp_authorization_code':'PRIVATE_SMTP_CODE'})
            raw=(directory/'status.json').read_text(encoding='utf-8')
            self.assertNotIn('PRIVATE_', raw)
            self.assertNotIn('private@example.com', raw)
            state=json.loads(raw)
            self.assertEqual(state['tool_calls'], 1)
            self.assertEqual(state['last_tool'], 'email.list_contacts')
            self.assertFalse(state['last_tool_failed'])
            self.assertEqual(state['advertised_tools'], 7)
            self.assertFalse(state['connected'])

    def test_diagnostic_history_is_bounded(self):
        with tempfile.TemporaryDirectory() as folder:
            directory=Path(folder)
            for _ in range(70): diagnostic(directory, 'connected')
            state=json.loads((directory/'status.json').read_text(encoding='utf-8'))
            self.assertEqual(len(state['events']), 40)
            self.assertEqual(state['connection_count'], 70)


if __name__=='__main__': unittest.main()
