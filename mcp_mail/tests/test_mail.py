import json
from pathlib import Path
import smtplib
import tempfile
import unittest
from unittest.mock import patch
from urllib.error import URLError

from mail_core import MailService,MailError,load_config,Board
from mail_service import Protocol,TOOLS

class FakeBoard:
    def __init__(self):self.turn=10;self.view={};self.phrase='';self.online=True;self.boot='test-boot';self.claims=0
    def request(self,action,**fields):
        if not self.online:raise MailError('board offline')
        if action=='show':
            if (fields['draft_id'],fields['revision'],fields['digest'])!=tuple(self.view.get(k) for k in ('draft_id','revision','digest')):
                self.view={k:fields[k] for k in ('draft_id','revision','digest')};self.view.update(display_turn=self.turn,active=True,claimed=False)
            return {**self.view,'ok':True,'boot_id':self.boot,'displayed':True}
        if action=='claim':
            if any(fields[k]!=self.view.get(k) for k in ('draft_id','revision','digest')) or fields['boot_id']!=self.boot:raise MailError('changed')
            if self.turn<=self.view['display_turn'] or self.phrase!='确认发送':raise MailError('not confirmed')
            self.claims+=1;self.view.update(claimed=True,confirmation_turn=self.turn)
            return {**self.view,'displayed':True}
        if action in ('clear','result'):self.view['active']=False;return {'ok':True}
        return {'ok':True,'device_id':'test','firmware':'test','active':self.view.get('active',False)}
    def confirm(self):self.turn+=1;self.phrase='确认发送'

class FakeSMTP:
    mode='';opened=0;data_calls=0;messages=[];recipients=[]
    def __init__(self,*a,**kw):type(self).opened+=1
    def ehlo(self):return 250,b'ok'
    def login(self,*a):
        if self.mode=='auth':raise smtplib.SMTPAuthenticationError(535,b'bad auth')
    def mail(self,sender):self.sender=sender;return 250,b'ok'
    def rcpt(self,recipient):type(self).recipients.append(recipient);return 250,b'ok'
    def data(self,data):
        type(self).data_calls+=1;type(self).messages.append(data)
        if self.mode=='data':raise smtplib.SMTPServerDisconnected('lost')
        return 250,b'accepted'
    def quit(self):
        if self.mode=='quit':raise smtplib.SMTPServerDisconnected('quit lost')
    def close(self):pass

class MailTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory();self.addCleanup(self.tmp.cleanup)
        self.cfg={'sender':'fixture-owner@example.com','smtp_authorization_code':'FAKE_LOCAL_TEST_CODE',
            'smtp_host':'smtp.qq.com','smtp_port':465,'contacts':[{'name':'测试联系人1','email':'fixture-contact-1@example.com','aliases':['文彦诚','另一邮箱']}]}
        self.board=FakeBoard();FakeSMTP.mode='';FakeSMTP.opened=FakeSMTP.data_calls=0;FakeSMTP.messages=[];FakeSMTP.recipients=[]
        self.service=MailService(self.cfg,Path(self.tmp.name),self.board,FakeSMTP)
    def draft(self):return self.service.save_draft('文彦诚','测试邮件','明天上午十点见。')['draft']
    def test_compose_edit_persist(self):
        d=self.draft();self.assertEqual(d['recipient'],'fixture-contact-1@example.com')
        self.board.turn+=1
        edited=self.service.save_draft('另一邮箱','时间修改','明天上午十一点见，谢谢老师。',d['id'],1)['draft']
        self.assertEqual(edited['revision'],2);self.assertNotEqual(d['digest'],edited['digest'])
        reopened=MailService(self.cfg,Path(self.tmp.name),self.board,FakeSMTP)
        self.assertEqual(reopened.get_draft()['body'],edited['body']);self.assertEqual(FakeSMTP.opened,0)
    def test_unknown_contact_and_headers(self):
        for args in [('陌生人','测试','正文'),('文彦诚','hello\nBcc: other@example.com','正文')]:
            with self.assertRaises(MailError):self.service.save_draft(*args)
        self.assertEqual(FakeSMTP.opened,0)
    def test_no_actual_confirmation(self):
        d=self.draft()
        with self.assertRaises(MailError):self.service.send_confirmed(d['id'],1)
        self.assertEqual(FakeSMTP.opened,0)
    def test_missing_authorization_stays_local(self):
        self.cfg['smtp_authorization_code']='';d=self.draft();self.board.confirm()
        with self.assertRaisesRegex(MailError,'smtp_authorization_code'):self.service.send_confirmed(d['id'],1)
        self.assertEqual(self.board.claims,0);self.assertEqual(FakeSMTP.opened,0)
    def test_board_offline_saved_but_not_sendable(self):
        self.board.online=False;r=self.service.save_draft('文彦诚','标题','正文')
        self.assertFalse(r['tft_requested']);self.assertEqual(self.service.get_draft()['subject'],'标题')
        self.board.online=True;self.service.show_draft();self.board.confirm()
        self.assertTrue(self.service.send_confirmed(r['draft']['id'],1)['sent'])
    def test_edit_invalidates_confirmation_and_stale_revision(self):
        d=self.draft();self.board.confirm()
        self.service.save_draft('文彦诚','新标题','新正文',d['id'],1)
        with self.assertRaises(MailError):self.service.send_confirmed(d['id'],1)
        with self.assertRaises(MailError):self.service.send_confirmed(d['id'],2)
        self.board.confirm();self.assertTrue(self.service.send_confirmed(d['id'],2)['sent'])
    def test_exact_send_and_duplicate_deduplication(self):
        d=self.draft();self.board.confirm()
        self.assertTrue(self.service.send_confirmed(d['id'],1)['sent'])
        self.assertTrue(self.service.send_confirmed(d['id'],1)['already_sent'])
        self.assertEqual(FakeSMTP.data_calls,1);self.assertEqual(FakeSMTP.recipients,['fixture-contact-1@example.com'])
        from email import message_from_bytes
        from email.policy import default
        msg=message_from_bytes(FakeSMTP.messages[0],policy=default)
        self.assertEqual(str(msg['Subject']),'测试邮件');self.assertIn('上午十点',msg.get_content())
        self.assertEqual(str(msg['From']),'fixture-owner@example.com')
    def test_auth_failure_not_retried(self):
        d=self.draft();self.board.confirm();FakeSMTP.mode='auth'
        r=self.service.send_confirmed(d['id'],1);self.assertEqual(r['status'],'failed');self.assertEqual(FakeSMTP.data_calls,0)
        FakeSMTP.mode=''
        with self.assertRaises(MailError):self.service.send_confirmed(d['id'],1)
        self.assertEqual(FakeSMTP.opened,1)
    def test_uncertain_data_is_sealed(self):
        d=self.draft();self.board.confirm();FakeSMTP.mode='data'
        self.assertEqual(self.service.send_confirmed(d['id'],1)['status'],'uncertain')
        with self.assertRaises(MailError):self.service.send_confirmed(d['id'],1)
        self.assertEqual(FakeSMTP.data_calls,1)
    def test_quit_failure_after_acceptance_remains_sent(self):
        d=self.draft();self.board.confirm();FakeSMTP.mode='quit'
        self.assertTrue(self.service.send_confirmed(d['id'],1)['sent'])
    def test_restart_sending_marks_uncertain(self):
        d=self.draft();self.service.write(d,'sending')
        other=MailService(self.cfg,Path(self.tmp.name),self.board,FakeSMTP)
        self.assertEqual(other.get_draft()['status'],'uncertain')
    def test_cancel_and_read(self):
        d=self.draft();self.service.cancel_draft(d['id'])
        self.assertEqual(self.service.get_draft()['status'],'cancelled')
        with self.assertRaises(MailError):self.service.send_confirmed(d['id'],1)
    def test_rpc_schema_and_notification_cannot_send(self):
        p=Protocol(self.service)
        r=p.dispatch({'jsonrpc':'2.0','id':1,'method':'tools/list'})
        self.assertEqual(len(r['result']['tools']),7)
        self.assertIsNone(p.dispatch({'jsonrpc':'2.0','method':'tools/call','params':{'name':'email.send_confirmed','arguments':{}}}))
        r=p.dispatch({'jsonrpc':'2.0','id':1,'method':'tools/call','params':{'name':'email.send_confirmed','arguments':{'draft_id':'x','revision':1,'confirmed':True}}})
        self.assertTrue(r['result']['isError']);self.assertEqual(FakeSMTP.opened,0)
    def test_saved_local_configuration(self):
        config_path = Path(self.tmp.name) / 'config.local.json'
        examples = Path(__file__).resolve().parents[1]
        config = json.loads((examples / 'config.local.json.example').read_text(encoding='utf-8'))
        config.update(board_key='a' * 64, board_device_id='02:00:00:00:00:01',
                      mcp_endpoint='wss://api.xiaozhi.me/mcp/?token=example-test-token')
        config_path.write_text(json.dumps(config), encoding='utf-8')
        (config_path.parent / 'contacts.json').write_bytes((examples / 'contacts.json.example').read_bytes())
        cfg = load_config(config_path)
        self.assertEqual(cfg['sender'], 'owner@example.com')
        self.assertEqual(cfg['board_url'], 'auto')
        self.assertEqual(cfg['contacts'][0]['email'], 'recipient@example.com')
    def test_ip_change_rediscovered_without_firmware_change(self):
        b=Board({'board_url':'auto','board_key':'f'*64,'board_device_id':'test-device'})
        b.cached_url='http://192.0.2.200';b.discover=lambda:'http://198.51.100.200'
        seen=[]
        class Reply:
            def __enter__(self):return self
            def __exit__(self,*a):pass
            def read(self,n):return b'{"ok":true,"device_id":"test-device"}'
        def open_request(request,timeout):
            seen.append(request.full_url)
            if len(seen)==1:raise URLError('old IP no longer responds')
            self.assertEqual(request.get_header('Authorization'),'Bearer '+'f'*64)
            return Reply()
        b.opener.open=open_request
        self.assertTrue(b.request('status')['ok'])
        self.assertEqual(seen,['http://192.0.2.200/api/mail/bridge','http://198.51.100.200/api/mail/bridge'])
    def test_udp_discovery_pins_device_id(self):
        b=Board({'board_url':'auto','board_key':'f'*64,'board_device_id':'target'})
        class UDP:
            closed=False;count=0
            def setsockopt(self,*a):pass
            def bind(self,*a):pass
            def setblocking(self,*a):pass
            def sendto(self,payload,where):
                assert payload==b'XZMAIL_DISCOVER_V1' and where[1]==38245
            def recvfrom(self,n):
                self.count+=1
                return json.dumps({'service':'xiaozhi-mail-v1','device_id':'other' if self.count==1 else 'target','port':80}).encode(),('192.168.50.200',38245)
            def close(self):self.closed=True
        udp=UDP()
        with patch('mail_core.socket.socket',return_value=udp),patch('mail_core.socket.getaddrinfo',return_value=[]),patch('mail_core.select.select',return_value=([udp],[],[])):
            self.assertEqual(b.discover(),'http://192.168.50.200')
        self.assertTrue(udp.closed);self.assertEqual(udp.count,2)

if __name__=='__main__':unittest.main()
