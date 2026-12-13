"""Local drafts, LAN TFT bridge and QQ SMTP. No model or SMTP password on ESP32."""
from __future__ import annotations

from contextlib import closing
from email.message import EmailMessage
from email.policy import SMTP
from email.utils import formatdate, make_msgid
import hashlib
import ipaddress
import json
from pathlib import Path
import re
import select
import smtplib
import socket
import sqlite3
import ssl
import time
import unicodedata
from urllib.error import URLError, HTTPError
from urllib.parse import urlsplit
from urllib.request import Request, build_opener, ProxyHandler, HTTPRedirectHandler
import uuid

MAX_PHOTO_BYTES = 1024 * 1024
_KEEP_ATTACHMENT = object()


def jpeg_dimensions(data: bytes) -> tuple[int, int]:
    """Validate bounded native JPEG framing and read its SOF dimensions."""
    if not isinstance(data, bytes) or not 4 < len(data) <= MAX_PHOTO_BYTES or not (
            data.startswith(b'\xff\xd8') and data.endswith(b'\xff\xd9')):
        raise MailError('摄像头没有返回完整 JPEG 照片，请重新拍摄')
    pos = 2
    while pos + 4 <= len(data):
        if data[pos] != 0xff: break
        while pos < len(data) and data[pos] == 0xff: pos += 1
        if pos >= len(data): break
        marker = data[pos]; pos += 1
        if marker in (0xd9, 0xda): break
        if marker == 0x01 or 0xd0 <= marker <= 0xd8: continue
        if pos + 2 > len(data): break
        size = int.from_bytes(data[pos:pos+2], 'big')
        if size < 2 or pos + size > len(data): break
        if marker in (0xc0,0xc1,0xc2,0xc3,0xc5,0xc6,0xc7,0xc9,0xca,0xcb,0xcd,0xce,0xcf):
            if size < 8: break
            h = int.from_bytes(data[pos+3:pos+5], 'big')
            w = int.from_bytes(data[pos+5:pos+7], 'big')
            if 0 < w <= 4096 and 0 < h <= 4096: return w, h
            break
        pos += size
    raise MailError('JPEG 照片分辨率信息无效，请重新拍摄')

class MailError(Exception):
    """Message safe to return to the model; never contains a credential."""

def norm(value: str) -> str:
    return ''.join(c for c in unicodedata.normalize('NFKC', value).casefold() if c not in ' ()\t\r\n')

def text(value, limit: int, label: str, header=False) -> str:
    if not isinstance(value, str) or not value.strip() or '\0' in value or len(value.encode('utf-8')) > limit:
        raise MailError(f'{label}不能为空，且最多 {limit} 个 UTF-8 字节')
    if header and ('\r' in value or '\n' in value):
        raise MailError(f'{label}不能含换行')
    return value.strip()

def address(value: str) -> str:
    if not isinstance(value,str) or not re.fullmatch(r'[A-Za-z0-9.!#$%&\x27*+/=?^_`{|}~-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}',value):
        raise MailError('配置中有无效邮箱地址')
    return value

def load_config(path: Path) -> dict:
    c = json.loads(path.read_text(encoding='utf-8-sig'))
    c['sender'] = address(c['sender'])
    if c.get('smtp_host') != 'smtp.qq.com' or c.get('smtp_port') != 465:
        raise MailError('本版使用 QQ 邮箱 smtp.qq.com:465 / TLS')
    if not re.fullmatch('[0-9a-f]{64}',c.get('board_key','')):
        raise MailError('缺少电脑与开发板的配对配置')
    endpoint = c.get('mcp_endpoint','').replace('wss\\://','wss://')
    parsed = urlsplit(endpoint)
    if parsed.scheme != 'wss' or parsed.hostname != 'api.xiaozhi.me' or parsed.path != '/mcp/' or not parsed.query.startswith('token='):
        raise MailError('MCP 接入点格式不正确，请在 config.local.json 填写完整地址')
    c['mcp_endpoint'] = endpoint
    c['contacts'] = json.loads((path.parent/c.get('contacts_file','contacts.json')).read_text(encoding='utf-8-sig'))
    for contact in c['contacts']:
        contact['name'] = text(contact['name'],96,'联系人名称',True)
        contact['email'] = address(contact['email'])
        if not isinstance(contact.get('aliases',[]),list): raise MailError('联系人 aliases 应为列表')
    return c

class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self,*args,**kwargs): return None

class Board:
    def __init__(self,c:dict):
        self.config=c
        self.cached_url=None
        self.opener=build_opener(ProxyHandler({}),NoRedirect())

    def discover(self) -> str:
        sockets=[]
        try:
            interfaces={'0.0.0.0'}
            try: interfaces.update(a[4][0] for a in socket.getaddrinfo(socket.gethostname(),None,socket.AF_INET))
            except OSError: pass
            for local in interfaces:
                if local.startswith('127.'): continue
                s=None
                try:
                    s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)
                    s.setsockopt(socket.SOL_SOCKET,socket.SO_BROADCAST,1)
                    s.bind((local,0));s.setblocking(False)
                    s.sendto(b'XZMAIL_DISCOVER_V1',('255.255.255.255',38245));sockets.append(s)
                except OSError:
                    if s is not None:s.close()
            until=time.monotonic()+1.4
            while sockets and time.monotonic()<until:
                ready,_,_=select.select(sockets,[],[],max(0,until-time.monotonic()))
                for s in ready:
                    data,peer=s.recvfrom(1024)
                    try: info=json.loads(data)
                    except (ValueError,UnicodeError): continue
                    if info.get('service')=='xiaozhi-mail-v1' and info.get('device_id')==self.config['board_device_id'] and info.get('port')==80:
                        return f'http://{peer[0]}'
            raise MailError('没有找到开发板。请开机并接入同一可互访局域网；必要时在 board_url 填当前网页地址，无需重新编译。')
        finally:
            for s in sockets:s.close()

    def request(self,action:str,**fields) -> dict:
        data=json.dumps({'action':action,**fields},ensure_ascii=False,separators=(',',':')).encode('utf-8')
        if len(data)>=6144: raise MailError('草稿转义后过长，请缩短正文')
        for attempt in range(2):
            manual=self.config.get('board_url','auto')
            url=manual if manual and manual!='auto' else self.cached_url or self.discover()
            parsed=urlsplit(url)
            try:
                addresses=socket.getaddrinfo(parsed.hostname,parsed.port or 80,socket.AF_INET)
                private=all(ipaddress.ip_address(a[4][0]).is_private for a in addresses)
            except (OSError,ValueError): private=False
            if parsed.scheme!='http' or parsed.username or parsed.password or not private or parsed.path not in ('','/'):
                raise MailError('board_url 必须是开发板的局域网 HTTP 地址或 auto')
            req=Request(url.rstrip('/')+'/api/mail/bridge',data=data,headers={
                'Content-Type':'application/json','Authorization':'Bearer '+self.config['board_key']},method='POST')
            try:
                with self.opener.open(req,timeout=4) as r: reply=json.loads(r.read(8192))
                if reply.get('device_id')!=self.config['board_device_id']: raise ValueError('different device')
                self.cached_url=url
                if not reply.get('ok'): raise MailError(reply.get('error','开发板拒绝了操作'))
                return reply
            except MailError: raise
            except (OSError,ValueError,URLError,HTTPError):
                self.cached_url=None
                if attempt or manual not in ('','auto'): raise MailError('开发板连接或配对失败：请检查固件、供电、局域网及 board_url') from None
        raise MailError('开发板不可用')

    def capture_photo(self) -> dict:
        """Only explicit capture asks the board for a fresh image; never retry a
        consumed image or silently substitute a different camera frame."""
        try:
            started = self.request('photo_start')
        except MailError as e:
            if 'Unknown mail action' in str(e):
                raise MailError('开发板固件尚不支持邮件拍照附件，请烧录 2.13.1-mail-photo.1 或更新版本') from None
            raise
        photo_id = started.get('photo_id')
        if type(photo_id) != int or not 0 < photo_id <= 0xffffffff or not self.cached_url:
            raise MailError('开发板没有返回有效的拍照请求编号')
        complete = False
        try:
            deadline = time.monotonic() + 27
            while time.monotonic() < deadline:
                request = Request(self.cached_url+'/api/mail/bridge',
                    data=json.dumps({'action':'photo_fetch','photo_id':photo_id}).encode(),
                    headers={'Content-Type':'application/json','Authorization':'Bearer '+self.config['board_key']},method='POST')
                with self.opener.open(request, timeout=8) as response:
                    if response.status == 202:
                        pending = json.loads(response.read(2048))
                        if not pending.get('ok') or pending.get('device_id') != self.config['board_device_id']:
                            raise MailError('摄像头抓拍状态无效')
                    elif response.headers.get_content_type() == 'image/jpeg':
                        if response.headers.get('X-Device-Id') != self.config['board_device_id']:
                            raise MailError('照片来源开发板不匹配')
                        data = response.read(MAX_PHOTO_BYTES + 1)
                        w, h = jpeg_dimensions(data)
                        if str(w) != response.headers.get('X-Image-Width') or str(h) != response.headers.get('X-Image-Height'):
                            raise MailError('照片尺寸与开发板返回信息不一致')
                        complete = True
                        return {'data':data,'width':w,'height':h}
                    else:
                        reply = json.loads(response.read(2048))
                        error = reply.get('error','')
                        raise MailError('摄像头拍照失败（'+str(error)[:64]+'）。请检查底板供电、USB 摄像头，或稍后重拍。')
                time.sleep(.25)
            raise MailError('摄像头抓拍超时，未添加照片；请检查摄像头后重试')
        except (OSError, ValueError, URLError, HTTPError):
            raise MailError('读取摄像头照片失败，未添加附件；请检查局域网并重新拍摄') from None
        finally:
            if not complete:
                try: self.request('photo_cancel', photo_id=photo_id)
                except MailError: pass

def digest_draft(d:dict) -> str:
    fields = {k:d[k] for k in ('id','revision','recipient_name','recipient','subject','body')}
    if d.get('attachment'): fields['attachment'] = d['attachment']
    return hashlib.sha256(json.dumps(fields,
                                     ensure_ascii=False,sort_keys=True,separators=(',',':')).encode()).hexdigest()

def draft_text(d:dict) -> str:
    a = d.get('attachment')
    photo = (f"\n\n附件：摄像头照片 1 张\n{a['width']}×{a['height']} · {a['bytes']} 字节\n拍摄：{a['captured_at']}" if a else '')
    return f"收件人：{d['recipient_name']}\n{d['recipient']}\n\n主题：{d['subject']}\n\n{d['body']}{photo}\n\n——草稿第{d['revision']}版——\n可继续口述修改。\n确认发送前，请翻页核对。\n准备好后单独说：确认发送"

class MailService:
    def __init__(self,config:dict,directory:Path,board=None,smtp_factory=None):
        self.c=config;self.directory=directory
        directory.mkdir(parents=True,exist_ok=True)
        self.db=directory/'drafts.sqlite3'
        self.board=board or Board(config)
        self.smtp_factory=smtp_factory or smtplib.SMTP_SSL
        with self.connect() as db:
            db.execute('CREATE TABLE IF NOT EXISTS drafts (id TEXT PRIMARY KEY, revision INTEGER, status TEXT, data TEXT)')
            db.execute('CREATE TABLE IF NOT EXISTS attempts (id TEXT, revision INTEGER, turn INTEGER, status TEXT, PRIMARY KEY(id,revision))')
            db.execute('CREATE TABLE IF NOT EXISTS attachments (draft_id TEXT PRIMARY KEY, sha256 TEXT NOT NULL, data BLOB NOT NULL)')
            db.execute("UPDATE drafts SET status='uncertain' WHERE status='sending'")
            db.execute("UPDATE attempts SET status='uncertain' WHERE status='sending'")

    def connect(self):
        db=sqlite3.connect(self.db,timeout=10)
        db.execute('PRAGMA synchronous=FULL')
        db.execute('PRAGMA secure_delete=ON')
        return closing_connection(db)

    def contacts(self):
        return [{'name':c['name'],'email':c['email'],'aliases':c.get('aliases',[])} for c in self.c['contacts']]

    def resolve_contact(self,name):
        if not isinstance(name,str): raise MailError('请使用通讯录中的联系人名称')
        found=[c for c in self.c['contacts'] if any(norm(name)==norm(k) for k in [c['name'],c['email'],*c.get('aliases',[])])]
        if len(found)!=1: raise MailError('联系人不明确或未保存，请先查询联系人列表')
        return found[0]

    def get_draft(self,draft_id=''):
        with self.connect() as db:
            row=db.execute('SELECT status,data FROM drafts WHERE id=?',(draft_id,)).fetchone() if draft_id else db.execute(
                "SELECT status,data FROM drafts ORDER BY rowid DESC LIMIT 1").fetchone()
        if not row: raise MailError('还没有邮件草稿，请先拟好收件人、主题和正文')
        d=json.loads(row[1]);d['status']=row[0]
        return d

    def write(self,d:dict,status:str,attachment_data=_KEEP_ATTACHMENT):
        with self.connect() as db:
            db.execute('INSERT INTO drafts VALUES(?,?,?,?) ON CONFLICT(id) DO UPDATE SET revision=excluded.revision,status=excluded.status,data=excluded.data',
                       (d['id'],d['revision'],status,json.dumps(d,ensure_ascii=False)))
            if attachment_data is None:
                db.execute('DELETE FROM attachments WHERE draft_id=?',(d['id'],))
            elif attachment_data is not _KEEP_ATTACHMENT:
                db.execute('INSERT INTO attachments VALUES(?,?,?) ON CONFLICT(draft_id) DO UPDATE SET sha256=excluded.sha256,data=excluded.data',
                           (d['id'],d['attachment']['sha256'],attachment_data))

    def attachment_data(self,d):
        a = d.get('attachment')
        if not a: return None
        with self.connect() as db:
            row = db.execute('SELECT sha256,data FROM attachments WHERE draft_id=?',(d['id'],)).fetchone()
        if not row or row[0] != a.get('sha256'):
            raise MailError('草稿照片缺失，请重拍并重新确认')
        data = row[1]
        if len(data) != a.get('bytes') or hashlib.sha256(data).hexdigest() != a.get('sha256'):
            raise MailError('草稿照片已变化，请重拍并重新确认')
        if jpeg_dimensions(data) != (a.get('width'),a.get('height')):
            raise MailError('草稿照片尺寸不匹配，请重新拍摄')
        return data

    def save_draft(self,contact_name:str,subject:str,body:str,draft_id:str='',expected_revision:int=0,camera_attachment:str='keep'):
        contact=self.resolve_contact(contact_name)
        subject=text(subject,192,'邮件主题',True);body=text(body,3000,'正文')
        if type(expected_revision)!=int or expected_revision<0: raise MailError('草稿版本不正确')
        if camera_attachment not in ('keep','capture','remove'): raise MailError('照片操作应为 keep、capture 或 remove')
        if draft_id:
            old=self.get_draft(draft_id)
            if old['status'] in ('sending','sent','uncertain','cancelled'): raise MailError('这封邮件已提交/取消，或状态待查；需要新建草稿')
            if old['revision']!=expected_revision: raise MailError('草稿版本已变化，请重新读取后修改')
            d={'id':draft_id,'revision':expected_revision+1}
            if old.get('attachment'): d['attachment'] = old['attachment'].copy()
        else:
            with self.connect() as db:
                pending=db.execute("SELECT id FROM drafts WHERE status IN ('draft','failed') LIMIT 1").fetchone()
            if pending: raise MailError('已有待处理草稿，请读取并修改该草稿，或先取消它')
            d={'id':uuid.uuid4().hex,'revision':1}
        attachment_data = _KEEP_ATTACHMENT
        if camera_attachment == 'capture':
            photo = self.board.capture_photo()
            attachment_data = photo['data']
            w, h = jpeg_dimensions(attachment_data)
            if (w, h) != (photo['width'],photo['height']): raise MailError('摄像头照片尺寸不一致')
            d['attachment'] = {'filename':f"camera_{d['id'][:8]}_v{d['revision']}.jpg",'content_type':'image/jpeg',
                'sha256':hashlib.sha256(attachment_data).hexdigest(),'bytes':len(attachment_data),
                'width':w,'height':h,'captured_at':time.strftime('%Y-%m-%d %H:%M:%S')}
        elif camera_attachment == 'remove':
            d.pop('attachment',None); attachment_data = None
        elif d.get('attachment'):
            self.attachment_data(d) # Preserve exactly the original frame, fail if its cache is lost.
        d.update(recipient_name=contact['name'],recipient=contact['email'],subject=subject,body=body)
        d['digest']=digest_draft(d)
        d['message_id']=make_msgid(domain='qq.com')
        d['created_at']=formatdate(localtime=True)
        d['status']='draft'
        self.write(d,'draft',attachment_data)
        return self.show_draft(d['id'])

    def show_draft(self,draft_id=''):
        d=self.get_draft(draft_id)
        if d['status'] not in ('draft','failed'): raise MailError('这封邮件不能再次作为待发草稿展示')
        try:
            view=self.board.request('show',draft_id=d['id'],revision=d['revision'],digest=d['digest'],text=draft_text(d))
            d['board_boot_id']=view['boot_id'];self.write(d,d['status'])
            shown=view.get('displayed',False)
            return {'draft':d,'tft_requested':True,'tft_displayed':shown,'requires_confirmation':True,
                    'note':'草稿已交给 TFT；可继续修改。用户看过草稿后须单独说“确认发送”。' }
        except MailError as e:
            return {'draft':d,'tft_requested':False,'requires_confirmation':True,'error':str(e),
                    'note':'已保存但尚未显示到开发板，不能发送；连接后调用 show_draft。'}

    def cancel_draft(self,draft_id=''):
        d=self.get_draft(draft_id)
        if d['status'] in ('sending','sent','uncertain'): raise MailError('邮件已提交或结果待查，不能当作未发送草稿取消')
        self.write(d,'cancelled',None)
        try: self.board.request('clear',draft_id=d['id'],revision=d['revision'],digest=d['digest'])
        except MailError: pass
        return {'cancelled':True,'draft_id':d['id']}

    def send_confirmed(self,draft_id:str,revision:int):
        d=self.get_draft(draft_id)
        if type(revision)!=int or revision!=d['revision']: raise MailError('草稿版本已改变，请重新展示并确认')
        if d['status']=='sent': return {'sent':True,'already_sent':True,'message_id':d['message_id'],'note':'已提交过，不会重复发送'}
        if d['status'] not in ('draft','failed'): raise MailError('此版本已有发送尝试或状态待查，禁止重复发送；请先核查结果')
        if not self.c.get('smtp_authorization_code','').strip(): raise MailError('请先在电脑 config.local.json 的 smtp_authorization_code 填 QQ 邮箱授权码，再重启邮件工具')
        if not any(c['email']==d['recipient'] for c in self.c['contacts']): raise MailError('收件人已不在通讯录中，请重新拟草稿')
        if not d.get('board_boot_id'): raise MailError('请先成功展示到 TFT，再单独说确认发送')
        if digest_draft(d) != d['digest']: raise MailError('草稿内容或照片信息已改变，请重新拟稿并确认')
        photo = self.attachment_data(d) # Validate bytes before consuming user confirmation or opening SMTP.
        receipt=self.board.request('claim',draft_id=d['id'],revision=d['revision'],digest=d['digest'],boot_id=d['board_boot_id'])
        if not receipt.get('claimed') or not receipt.get('displayed'): raise MailError('没有得到开发板对此版草稿的实际确认')
        with self.connect() as db:
            current=db.execute('SELECT revision,status FROM drafts WHERE id=?',(d['id'],)).fetchone()
            if current is None or current[0]!=revision or current[1] not in ('draft','failed'):
                raise MailError('草稿或发送状态已经变化，请重新读取')
            try: db.execute('INSERT INTO attempts VALUES(?,?,?,?)',(d['id'],revision,receipt['confirmation_turn'],'sending'))
            except sqlite3.IntegrityError: raise MailError('此版本已经尝试发送，不能自动重试；请核查结果后新建或修改草稿') from None
            db.execute("UPDATE drafts SET status='sending' WHERE id=?",(d['id'],))
        smtp=None;data_started=False
        try:
            msg=EmailMessage(policy=SMTP)
            msg['From']=self.c['sender'];msg['To']=d['recipient'];msg['Subject']=d['subject']
            msg['Date']=d['created_at'];msg['Message-ID']=d['message_id'];msg.set_content(d['body'])
            if photo is not None:
                msg.add_attachment(photo,maintype='image',subtype='jpeg',filename=d['attachment']['filename'])
            smtp=self.smtp_factory(self.c['smtp_host'],self.c['smtp_port'],timeout=8,context=ssl.create_default_context())
            smtp.ehlo();smtp.login(self.c['sender'],self.c['smtp_authorization_code'].strip())
            code,_=smtp.mail(self.c['sender'])
            if code!=250: raise smtplib.SMTPSenderRefused(code,b'rejected',self.c['sender'])
            code,_=smtp.rcpt(d['recipient'])
            if code not in (250,251): raise smtplib.SMTPRecipientsRefused({d['recipient']:(code,b'rejected')})
            data_started=True
            code,_=smtp.data(msg.as_bytes())
            if code!=250: raise smtplib.SMTPDataError(code,b'rejected')
            status='sent';message='邮件已提交给 QQ 发信服务器。'
        except (OSError,smtplib.SMTPException) as e:
            status='uncertain' if data_started and not isinstance(e,smtplib.SMTPDataError) else 'failed'
            message=('发信连接在提交过程中中断，结果不确定。请核查收件邮箱，程序不会自动重发。' if status=='uncertain'
                     else f'邮件未成功提交（{type(e).__name__}）。请检查授权码、SMTP 服务和网络；修改草稿后重新确认。')
        finally:
            if smtp:
                try:smtp.quit()
                except (OSError,smtplib.SMTPException):smtp.close()
        # Keep an interrupted attempt sealed as uncertain; never blindly resend.
        self.write(d,status,None if status=='sent' else _KEEP_ATTACHMENT)
        with self.connect() as db:db.execute('UPDATE attempts SET status=? WHERE id=? AND revision=?',(status,d['id'],revision))
        try:self.board.request('result',draft_id=d['id'],revision=revision,digest=d['digest'],message=message)
        except MailError:pass
        return {'sent':status=='sent','status':status,'message_id':d['message_id'],'recipient':d['recipient'],'note':message}

    def status(self):
        result={'sender':self.c['sender'],'smtp_configured':bool(self.c.get('smtp_authorization_code','').strip()),'contacts':self.contacts()}
        result['camera_attachment_supported'] = True
        result['camera_attachment_ready'] = False
        result['camera_attachment_requires_preview'] = False
        result['camera_capture_policy'] = ('预览关闭也可直接抓拍；enabled/live/stream_open=false 或 phase=off 不是拍照失败。'
            '明确要求照片附件时使用 email.save_draft 的 camera_attachment=capture，程序临时启动摄像头并恢复预览原状态。'
            '实际能否拍摄以 capture 的返回结果为准，仍需底板正常供电、摄像头接入 USB-A。')
        try:
            r=self.board.request('status');result['board']={k:r.get(k) for k in ('device_id','firmware','active','displayed','revision','camera_attachment_available')}
            result['camera_attachment_ready'] = r.get('camera_attachment_available') is True
        except MailError as e:result['board_error']=str(e)
        return result

class closing_connection:
    """sqlite's built-in context manager commits but doesn't close its handle."""
    def __init__(self,db):self.db=db
    def __enter__(self):return self.db
    def __exit__(self,kind,value,tb):
        try:
            if kind is None:self.db.commit()
            else:self.db.rollback()
        finally:self.db.close()
