"""Photo attachments through the real draft/MIME policy; no camera/cloud/SMTP."""
from email import message_from_bytes
from email.message import Message
from email.policy import default
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from mail_core import Board, MailError, MailService, MAX_PHOTO_BYTES, jpeg_dimensions
from mail_service import Protocol, TOOLS
from test_mail import FakeBoard, FakeSMTP


def jpeg(width=640, height=480, sample=0):
    # Bounded baseline SOF fixture. Only framing/dimensions and transport bytes
    # are under test here; actual sensor/JPEG encoder behavior is not simulated.
    return (b'\xff\xd8\xff\xc0\x00\x11\x08'+height.to_bytes(2,'big')+
            width.to_bytes(2,'big')+b'\x03\x01\x11\x00\x02\x11\x00\x03\x11\x00'+
            b'\xff\xda\x00\x08\x01\x01\x00\x00\x3f\x00'+bytes([sample])+b'\xff\xd9')


class PhotoBoard(FakeBoard):
    def __init__(self):
        super().__init__(); self.captures=0; self.bad_photo=False; self.shown=''

    def capture_photo(self):
        if not self.online: raise MailError('camera offline')
        self.captures += 1
        return {'data':b'broken' if self.bad_photo else jpeg(sample=self.captures), 'width':640, 'height':480}

    def request(self, action, **fields):
        if action=='show': self.shown=fields['text']
        return super().request(action, **fields)


class PhotoDraftTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(); self.addCleanup(self.temp.cleanup)
        self.config={'sender':'fixture-owner@example.com','smtp_authorization_code':'FAKE',
            'smtp_host':'smtp.qq.com','smtp_port':465,
            'contacts':[{'name':'测试联系人','email':'test@example.com'}]}
        self.board=PhotoBoard()
        FakeSMTP.mode=''; FakeSMTP.opened=FakeSMTP.data_calls=0; FakeSMTP.messages=[]; FakeSMTP.recipients=[]
        self.service=MailService(self.config,Path(self.temp.name),self.board,FakeSMTP)

    def draft(self, **kwargs):
        return self.service.save_draft('测试联系人','照片测试','请查收照片。',**kwargs)['draft']

    def photo_count(self):
        with self.service.connect() as db: return db.execute('SELECT count(*) FROM attachments').fetchone()[0]

    def test_plain_draft_does_not_capture(self):
        d=self.draft(); self.assertNotIn('attachment',d)
        self.assertEqual(self.board.captures,0); self.assertEqual(self.photo_count(),0)

    def test_edit_preserves_photo_and_send_is_exact_mime(self):
        d=self.draft(camera_attachment='capture'); photo=self.service.attachment_data(d)
        self.assertIn('640×480',self.board.shown)
        edited=self.service.save_draft('测试联系人','修改的主题','谢谢老师。',d['id'],1)['draft']
        self.assertEqual(self.board.captures,1)
        self.assertEqual(edited['attachment'],d['attachment'])
        self.assertEqual(self.service.attachment_data(edited),photo)
        self.board.confirm(); self.assertTrue(self.service.send_confirmed(d['id'],2)['sent'])
        msg=message_from_bytes(FakeSMTP.messages[0],policy=default)
        self.assertIn('谢谢老师',msg.get_body(preferencelist=('plain',)).get_content())
        attachments=list(msg.iter_attachments()); self.assertEqual(len(attachments),1)
        self.assertEqual(attachments[0].get_content_type(),'image/jpeg')
        self.assertEqual(attachments[0].get_filename(),d['attachment']['filename'])
        self.assertEqual(attachments[0].get_payload(decode=True),photo)
        self.assertEqual(self.photo_count(),0)
        self.assertTrue(self.service.send_confirmed(d['id'],2)['already_sent'])
        self.assertEqual(FakeSMTP.data_calls,1)

    def test_pending_photo_survives_service_restart(self):
        d=self.draft(camera_attachment='capture')
        again=MailService(self.config,Path(self.temp.name),self.board,FakeSMTP)
        self.assertEqual(again.attachment_data(again.get_draft()),jpeg(sample=1))
        self.assertEqual(again.get_draft()['attachment'],d['attachment'])

    def test_recapture_invalidates_previous_confirmation(self):
        d=self.draft(camera_attachment='capture'); self.board.confirm()
        new=self.service.save_draft('测试联系人','照片测试','请查收照片。',d['id'],1,'capture')['draft']
        self.assertNotEqual(d['digest'],new['digest']); self.assertNotEqual(d['attachment']['sha256'],new['attachment']['sha256'])
        with self.assertRaises(MailError): self.service.send_confirmed(d['id'],1)
        with self.assertRaises(MailError): self.service.send_confirmed(d['id'],2)
        self.assertEqual(FakeSMTP.opened,0)
        self.board.confirm(); self.assertTrue(self.service.send_confirmed(d['id'],2)['sent'])
        msg=message_from_bytes(FakeSMTP.messages[0],policy=default)
        self.assertEqual(list(msg.iter_attachments())[0].get_payload(decode=True),jpeg(sample=2))

    def test_remove_drops_cached_photo_and_sends_text_only(self):
        d=self.draft(camera_attachment='capture')
        new=self.service.save_draft('测试联系人','无图','现在不带照片。',d['id'],1,'remove')['draft']
        self.assertNotIn('attachment',new); self.assertEqual(self.photo_count(),0)
        self.board.confirm(); self.assertTrue(self.service.send_confirmed(d['id'],2)['sent'])
        self.assertFalse(message_from_bytes(FakeSMTP.messages[0],policy=default).is_multipart())

    def test_cancel_clears_photo_cache(self):
        d=self.draft(camera_attachment='capture'); self.service.cancel_draft(d['id'])
        self.assertEqual(self.photo_count(),0)

    def test_tampered_photo_is_rejected_before_claim_or_smtp(self):
        d=self.draft(camera_attachment='capture'); self.board.confirm()
        with self.service.connect() as db: db.execute('UPDATE attachments SET data=?',(jpeg(sample=99),))
        with self.assertRaisesRegex(MailError,'照片已变化'): self.service.send_confirmed(d['id'],1)
        self.assertEqual(self.board.claims,0); self.assertEqual(FakeSMTP.opened,0)

    def test_missing_photo_prevents_send_and_edit_keep(self):
        d=self.draft(camera_attachment='capture'); self.board.confirm()
        with self.service.connect() as db: db.execute('DELETE FROM attachments')
        with self.assertRaises(MailError): self.service.send_confirmed(d['id'],1)
        with self.assertRaises(MailError): self.service.save_draft('测试联系人','改主题','改正文',d['id'],1)
        self.assertEqual(self.board.captures,1); self.assertEqual(FakeSMTP.opened,0)

    def test_failed_recapture_preserves_previous_draft(self):
        d=self.draft(camera_attachment='capture'); self.board.online=False
        with self.assertRaises(MailError): self.service.save_draft('测试联系人','新主题','新正文',d['id'],1,'capture')
        self.assertEqual(self.service.get_draft()['revision'],1)
        self.assertEqual(self.service.attachment_data(d),jpeg(sample=1))

    def test_broken_capture_does_not_save_plain_fallback(self):
        self.board.bad_photo=True
        with self.assertRaises(MailError): self.draft(camera_attachment='capture')
        with self.assertRaises(MailError): self.service.get_draft()
        self.assertEqual(self.photo_count(),0)

    def test_failed_send_keeps_photo_without_reshooting(self):
        d=self.draft(camera_attachment='capture'); self.board.confirm(); FakeSMTP.mode='auth'
        self.assertEqual(self.service.send_confirmed(d['id'],1)['status'],'failed')
        self.assertEqual(self.service.attachment_data(d),jpeg(sample=1)); self.assertEqual(self.board.captures,1)

    def test_tool_schema_keeps_seven_tools_and_validates_photo_option(self):
        self.assertEqual(len(TOOLS),7)
        protocol=Protocol(self.service)
        args={'contact_name':'测试联系人','subject':'主题','body':'正文','camera_attachment':'capture'}
        result=protocol.dispatch({'jsonrpc':'2.0','id':1,'method':'tools/call','params':{'name':'email.save_draft','arguments':args}})
        self.assertFalse(result['result']['isError']); self.assertEqual(self.board.captures,1)
        raw=json.loads(result['result']['content'][0]['text'])
        self.assertEqual(raw['draft']['attachment']['sha256'],hashlib.sha256(jpeg(sample=1)).hexdigest())
        self.assertNotIn('data',raw['draft']['attachment'])
        args['camera_attachment']='file:///private.jpg'
        result=protocol.dispatch({'jsonrpc':'2.0','id':2,'method':'tools/call','params':{'name':'email.save_draft','arguments':args}})
        self.assertTrue(result['result']['isError']); self.assertEqual(self.board.captures,1)


class Response:
    def __init__(self, data, status=200, mime='application/json', **headers):
        self.data=data; self.status=status; self.headers=Message(); self.headers['Content-Type']=mime
        for k,v in headers.items(): self.headers[k.replace('_','-')]=v
    def __enter__(self): return self
    def __exit__(self,*args): pass
    def read(self,limit): return self.data[:limit]


class PhotoTransportTests(unittest.TestCase):
    def board(self,responses):
        board=Board({'board_url':'http://192.168.1.200','board_key':'f'*64,'board_device_id':'device'})
        seen=[]
        def opened(request, timeout):
            seen.append(json.loads(request.data))
            self.assertEqual(request.get_header('Authorization'),'Bearer '+'f'*64)
            return responses.pop(0)
        board.opener.open=opened
        return board,seen

    def start(self): return Response(b'{"ok":true,"device_id":"device","photo_id":12}')
    def cancel(self): return Response(b'{"ok":true,"device_id":"device"}')
    def image(self,data=None,device='device'):
        return Response(jpeg() if data is None else data,mime='image/jpeg',X_Device_Id=device,X_Image_Width='640',X_Image_Height='480')

    def test_nonblocking_poll_then_jpeg(self):
        board,seen=self.board([self.start(),Response(b'{"ok":true,"device_id":"device"}',202),self.image()])
        with patch('mail_core.time.sleep'): photo=board.capture_photo()
        self.assertEqual(photo['data'],jpeg()); self.assertEqual((photo['width'],photo['height']),(640,480))
        self.assertEqual([r['action'] for r in seen],['photo_start','photo_fetch','photo_fetch'])

    def test_other_board_image_rejected_and_slot_cancelled(self):
        board,seen=self.board([self.start(),self.image(device='different'),self.cancel()])
        with self.assertRaises(MailError): board.capture_photo()
        self.assertEqual(seen[-1],{'action':'photo_cancel','photo_id':12})

    def test_oversized_or_truncated_image_never_attached(self):
        for bad in [b'\xff\xd8broken',b'\xff\xd8'+b'x'*MAX_PHOTO_BYTES+b'\xff\xd9']:
            board,seen=self.board([self.start(),self.image(bad),self.cancel()])
            with self.assertRaises(MailError): board.capture_photo()
            self.assertEqual(seen[-1]['action'],'photo_cancel')

    def test_camera_error_and_old_firmware_are_actionable(self):
        board,seen=self.board([self.start(),Response(b'{"ok":false,"error":"ESP_ERR_TIMEOUT"}'),self.cancel()])
        with self.assertRaisesRegex(MailError,'ESP_ERR_TIMEOUT'): board.capture_photo()
        board,seen=self.board([Response(b'{"ok":false,"device_id":"device","error":"Unknown mail action"}')])
        with self.assertRaisesRegex(MailError,'2.13.1'): board.capture_photo()


if __name__=='__main__': unittest.main()
