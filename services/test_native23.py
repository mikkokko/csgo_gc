import unittest
from unittest.mock import patch
from native23 import Queue

class MatchTests(unittest.TestCase):
    def setUp(self):
        self.q=Queue(lambda:True)
        self.call=self.q.handle

    def test_solo(self):
        key=self.call('start 1 5 0').split()[1]
        self.assertTrue(self.call('start 2 6 0').startswith('queue'))
        offer=self.call('start 3 5 0').split()
        self.assertEqual(offer[0],'offer')
        self.assertEqual(self.call('poll '+key).split()[2],offer[2])
        self.call('stop '+key)
        self.assertEqual(self.call('poll '+offer[1]),'idle - 0')

    def test_directory(self):
        self.call('register 1 77 0 5 3 1 180')
        self.assertEqual(self.call('nearby 1 0 5'), '')
        self.assertEqual(self.call('nearby 2 0 5 4'), '')
        self.assertEqual(self.call('nearby 2 0 5 3'), '1 77 5 3 1 180')
        self.call('unregister 1')
        self.assertEqual(self.call('nearby 2 0 5'), '')

    def test_party_and_busy(self):
        self.assertTrue(self.call('start 1 5 123 2').startswith('offer'))
        self.assertEqual(self.call('start 2 5 0'),'idle - 0')
        self.assertTrue(self.call('start 3 5 456 4').startswith('queue'))

    def test_no_server(self):
        self.q.probe=lambda:False
        self.assertTrue(self.call('start 1 5 123 2').startswith('queue'))

    def test_expiry(self):
        with patch('native23.time.monotonic',return_value=0):
            key=self.call('start 1 5 0').split()[1]
        with patch('native23.time.monotonic',return_value=20):
            self.assertEqual(self.call('poll '+key),'idle - 0')

if __name__=='__main__':unittest.main()
