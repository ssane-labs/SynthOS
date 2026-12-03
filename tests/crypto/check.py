import os, subprocess, hashlib, hmac
from cryptography.hazmat.primitives.ciphers.aead import AESGCM, ChaCha20Poly1305
from cryptography.hazmat.primitives.asymmetric import x25519, ec, rsa, padding, utils
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
import sys
CT=sys.argv[1]
def run(*a): return subprocess.run([CT]+list(a),capture_output=True,text=True).stdout.split()
fails=0
def check(name, got, want):
    global fails
    if got!=want: fails+=1; print("FAIL",name, got[:80], want[:80])
H={'sha256':hashes.SHA256,'sha384':hashes.SHA384,'sha512':hashes.SHA512}
for n in [0,1,55,56,111,112,127,128,129,1000]:
    d=os.urandom(n)
    for h in ['sha256','sha384','sha512','sha1','md5']:
        check('hash'+h+str(n), run('hash',h,d.hex() or '00'[:0] if n else '')[0] if n else run('hash',h,'')[0], hashlib.new(h,d).hexdigest())
for n in [0,1,55,56,63,64,65,119,120,1000]:
    d=os.urandom(n)
    check('sha1-'+str(n), run('sha1',d.hex())[0] if n else run('sha1','')[0], hashlib.sha1(d).hexdigest())
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
for n in [0,1,63,64,65,128,129,1000]:
    d=os.urandom(n)
    check('blake2s'+str(n), run('hash','blake2s',d.hex())[0] if n else run('hash','blake2s','')[0], hashlib.blake2s(d).hexdigest())
    k=os.urandom(32)
    check('blake2s-key'+str(n), run('b2key',k.hex(),d.hex(),'16')[0] if n else run('b2key',k.hex(),'','16')[0],
          hashlib.blake2s(d,key=k,digest_size=16).hexdigest())
    check('hmac-blake2s'+str(n), run('hmac','blake2s',k.hex(),d.hex())[0] if n else run('hmac','blake2s',k.hex(),'')[0],
          hmac.new(k,d,hashlib.blake2s).hexdigest())
for kl in [16,24,32]:
    for i in range(4):
        k,pt=os.urandom(kl),os.urandom(16)
        ct=Cipher(algorithms.AES(k),modes.ECB()).encryptor().update(pt)
        check('aes%d'%kl, run('aes',k.hex(),pt.hex()), [ct.hex(), pt.hex()])
for h in ['sha256','sha384']:
    salt,ikm,info=os.urandom(13),os.urandom(40),os.urandom(9)
    want=HKDF(H[h](),77,salt,info).derive(ikm).hex()
    check('hkdf'+h, run('hkdf',h,salt.hex(),ikm.hex(),info.hex(),'77')[0], want)
for kl in [16,32]:
    for pl in [0,1,15,16,17,100,1000]:
        k,iv,aad,pt=os.urandom(kl),os.urandom(12),os.urandom(13),os.urandom(pl)
        r=run('gcm',k.hex(),iv.hex(),aad.hex(),pt.hex())
        check('gcm%d/%d'%(kl,pl), r, [AESGCM(k).encrypt(iv,pt,aad).hex(),'open-ok'])
for pl in [0,1,63,64,65,300]:
    k,iv,aad,pt=os.urandom(32),os.urandom(12),os.urandom(7),os.urandom(pl)
    check('chacha%d'%pl, run('chacha',k.hex(),iv.hex(),aad.hex(),pt.hex()), [ChaCha20Poly1305(k).encrypt(iv,pt,aad).hex(),'open-ok'])
for i in range(5):
    a=x25519.X25519PrivateKey.generate(); b=x25519.X25519PrivateKey.generate()
    ap=a.private_bytes(serialization.Encoding.Raw,serialization.PrivateFormat.Raw,serialization.NoEncryption())
    bp=b.public_key().public_bytes(serialization.Encoding.Raw,serialization.PublicFormat.Raw)
    check('x25519',run('x25519',ap.hex(),bp.hex())[0], a.exchange(b.public_key()).hex())
for cv,curve,h in [(0,ec.SECP256R1(),'sha256'),(1,ec.SECP384R1(),'sha384'),(0,ec.SECP256R1(),'sha384'),(1,ec.SECP384R1(),'sha256')]:
    for i in range(3):
        k=ec.generate_private_key(curve); size=curve.key_size//8
        sec=k.private_numbers().private_value.to_bytes(size,'big')
        pub=k.public_key().public_bytes(serialization.Encoding.X962,serialization.PublicFormat.UncompressedPoint)
        check('ecpub%d'%cv, run('ecpub',str(cv),sec.hex())[0], pub.hex())
        o=ec.generate_private_key(curve); opub=o.public_key().public_bytes(serialization.Encoding.X962,serialization.PublicFormat.UncompressedPoint)
        check('ecdh%d'%cv, run('ecdh',str(cv),sec.hex(),opub.hex())[0], k.exchange(ec.ECDH(),o.public_key()).hex())
        msg=os.urandom(50); dig=hashlib.new(h,msg).digest()
        sig=k.sign(dig, ec.ECDSA(utils.Prehashed(H[h]())))
        r,s=utils.decode_dss_signature(sig)
        rb=r.to_bytes((r.bit_length()+7)//8,'big'); sb=s.to_bytes((s.bit_length()+7)//8,'big')
        check('ecdsa%d'%cv, run('ecdsa',str(cv),pub.hex(),dig.hex(),rb.hex(),sb.hex())[0], 'valid')
        bad=bytearray(dig); bad[0]^=1
        check('ecdsa-bad%d'%cv, run('ecdsa',str(cv),pub.hex(),bytes(bad).hex(),rb.hex(),sb.hex())[0], 'invalid')
for bits in [2048,3072,4096]:
    k=rsa.generate_private_key(65537,bits); pn=k.public_key().public_numbers()
    n=pn.n.to_bytes((bits+7)//8,'big'); e=pn.e.to_bytes(3,'big')
    for h in ['sha256','sha384','sha512']:
        msg=os.urandom(30); dig=hashlib.new(h,msg).digest()
        s1=k.sign(msg,padding.PKCS1v15(),H[h]())
        check('rsa%d%s'%(bits,h), run('rsa',n.hex(),e.hex(),h,dig.hex(),s1.hex())[0],'valid')
        s2=k.sign(msg,padding.PSS(padding.MGF1(H[h]()),H[h]().digest_size),H[h]())
        check('pss%d%s'%(bits,h), run('pss',n.hex(),e.hex(),h,dig.hex(),s2.hex())[0],'valid')
        bad=bytearray(dig); bad[3]^=4
        check('pssbad', run('pss',n.hex(),e.hex(),h,bytes(bad).hex(),s2.hex())[0],'invalid')
for i in range(3):
    nh,dh=run('rsagen'); n=int(nh,16); d=int(dh,16)
    check('rsagen-bits', n.bit_length(), 2048)
    m=int.from_bytes(os.urandom(200),'big')
    check('rsagen-key', pow(pow(m,65537,n),d,n), m)
    msg=os.urandom(40); dig=hashlib.sha256(msg).digest()
    sig=bytes.fromhex(run('rsasign',nh,dh,dig.hex())[0])
    try:
        rsa.RSAPublicNumbers(65537,n).public_key().verify(sig,msg,padding.PKCS1v15(),hashes.SHA256()); ok='valid'
    except Exception: ok='invalid'
    check('rsasign', ok, 'valid')
# WPA2: the passphrase hash, the key expansion, the group key wrap and CCMP
from cryptography.hazmat.primitives.ciphers.aead import AESCCM
from cryptography.hazmat.primitives import keywrap
# IEEE 802.11i-2004 J.4: "password" on the network "IEEE"
check('pbkdf2-ieee', run('pbkdf2', b'password'.hex(), b'IEEE'.hex(), '4096', '32')[0],
      'f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e')
for pl, sl, r, n in [(8, 4, 1, 20), (13, 32, 2, 32), (63, 7, 4096, 32), (20, 20, 3, 50)]:
    pw, salt = os.urandom(pl), os.urandom(sl)
    check('pbkdf2', run('pbkdf2', pw.hex(), salt.hex(), str(r), str(n))[0],
          hashlib.pbkdf2_hmac('sha1', pw, salt, r, n).hex())
for n in [16, 48, 64, 80]:
    k, d = os.urandom(32), os.urandom(76)
    label = b'Pairwise key expansion\0'
    want = b''.join(hmac.new(k, label + d + bytes([i]), hashlib.sha1).digest() for i in range(4))[:n]
    check('prf%d' % n, run('prf', k.hex(), 'Pairwise key expansion', d.hex(), str(n))[0], want.hex())
for kl in [16, 32]:
    for n in [2, 3, 4, 5]:
        k, d = os.urandom(kl), os.urandom(n * 8)
        check('wrap%d-%d' % (kl, n), run('wrap', k.hex(), d.hex()),
              [keywrap.aes_key_wrap(k, d).hex(), 'unwrap-ok', 'tamper-refused'])
for pl in [0, 1, 15, 16, 17, 100, 1500]:
    for al in [22, 24, 28, 30]:
        k, nonce, aad, d = os.urandom(16), os.urandom(13), os.urandom(al), os.urandom(pl)
        want = AESCCM(k, tag_length=8).encrypt(nonce, d, aad).hex()
        check('ccm%d-%d' % (pl, al), run('ccm', k.hex(), nonce.hex(), aad.hex(), d.hex() if pl else ''),
              [want, 'open-ok', 'tamper-refused'])
# AES-XTS of disks: the sector number as a little-endian 16-byte tweak
for kl in [32, 64]:
    for sector, count in [(0, 1), (1, 2), (123456789, 3), (2**40 + 5, 1)]:
        k, d = os.urandom(kl), os.urandom(512 * count)
        want = b''.join(Cipher(algorithms.AES(k), modes.XTS((sector + i).to_bytes(16, 'little'))).encryptor()
                        .update(d[512 * i:512 * (i + 1)]) for i in range(count)).hex()
        check('xts%d-%d' % (kl, sector), run('xts', k.hex(), str(sector), d.hex()), [want, 'back-ok'])
pw, salt = os.urandom(12), os.urandom(32)
check('pbkdf2-sha256', run('pbkdf2', pw.hex(), salt.hex(), '1000', '32', 'sha256')[0],
      hashlib.pbkdf2_hmac('sha256', pw, salt, 1000, 32).hex())
print("crypto tests: %d failures" % fails)
sys.exit(1 if fails else 0)
