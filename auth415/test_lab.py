import unittest,uuid
import volume_lab as lab
D,S,G,H=(uuid.UUID(int=i).bytes for i in range(1,5))
pair={'Data':D,'System':S}
def page(key,role,group,xid=5):
    p=bytearray(4096)
    p[32:36]=b'APSB';p[24]=13;p[16]=xid
    p[240:256]=key;p[964]=role;p[1008:1024]=group
    return bytes(p)
def capacity(n):
    h=bytearray(4096);h[32:36]=b'NXSB';h[180]=n
    return h
class Tests(unittest.TestCase):
    def test_512(self):self.assertRaises(ValueError,lab.check_capacity,capacity(1))
    def test_4g(self):lab.check_capacity(capacity(8))
    def test_equal(self):lab.check_pair([page(D,64,G)+page(S,1,G)],pair)
    def test_old(self):lab.check_pair([page(D,64,G),page(D,64,H,3),page(S,1,G)],pair)
    def test_split(self):self.assertRaises(ValueError,lab.check_pair,[page(D,64,G),page(S,1,H)],pair)
    def test_missing(self):self.assertRaises(ValueError,lab.check_pair,[page(D,64,G)],pair)
    def test_empty(self):self.assertRaises(ValueError,lab.check_pair,[page(D,64,bytes(16)),page(S,1,bytes(16))],pair)
    def test_role(self):self.assertRaises(ValueError,lab.check_pair,[page(D,0,G),page(S,1,G)],pair)
    def test_conflict(self):self.assertRaises(ValueError,lab.check_pair,[page(D,64,G),page(S,1,G),page(S,1,H)],pair)
if __name__=='__main__':unittest.main(verbosity=2)
