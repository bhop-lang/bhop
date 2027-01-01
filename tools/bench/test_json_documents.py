import hashlib
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import json_documents as docs


class Documents(unittest.TestCase):
    def test_roundtrip(self):
        doc = {'flags': [True], 'score': 1.23456789}
        typed = {'flags': [True], 'score': 1.2345679, 'missing': None}
        self.assertTrue(docs.matches(doc, typed, True))
        self.assertFalse(docs.matches(doc, typed, False))
        self.assertFalse(docs.matches(doc, dict(typed, flags=[1]), True))
        self.assertFalse(docs.matches(doc, dict(typed, missing='x'), True))
        self.assertFalse(docs.matches(doc, dict(typed, score=1.3), True))
        self.assertFalse(docs.matches(doc, {'flags': [True]}, True))
        # Canada has integer coordinates that the f32 models emit as floats.
        self.assertTrue(docs.matches(47, 47.0, True))
        self.assertFalse(docs.matches(47, 47.0, False))
        self.assertFalse(docs.matches(47, 47.00001, True))
        self.assertFalse(docs.matches(2**60 + 1, float(2**60), True))
        self.assertFalse(docs.matches(1.0, True, True))

    def test_cache_only_stores_verified_bytes(self):
        raw = b'{"features":[]}\n'
        with tempfile.TemporaryDirectory() as tmp, patch.object(docs, 'urlopen') as fetch:
            path = Path(tmp) / 'canada.json'
            hashes = {'canada': hashlib.sha256(raw).hexdigest()}
            with patch.object(docs, 'CACHE', path.parent), patch.object(docs, 'HASHES', hashes):
                fetch.return_value.__enter__.return_value.read.side_effect = [b'bad', raw]
                with self.assertRaisesRegex(ValueError, 'canada'):
                    docs.documents()
                self.assertFalse(path.exists())
                self.assertEqual(docs.documents(), {'canada': raw})
                self.assertEqual(path.read_bytes(), raw)
                self.assertEqual(docs.documents(), {'canada': raw})
                self.assertEqual(fetch.call_count, 2)

    def test_local_files_are_verified_and_preserved(self):
        raw = b'{ "features": [1,2] }\n'
        with tempfile.TemporaryDirectory() as tmp, patch.object(docs, 'HASHES', {'canada': hashlib.sha256(raw).hexdigest()}):
            directory = Path(tmp)
            path = directory / 'canada.json'
            with self.assertRaises(FileNotFoundError):
                docs.documents(directory)
            path.write_bytes(raw)
            self.assertEqual(docs.documents(directory), {'canada': raw})
            path.write_bytes(b'{}')
            with self.assertRaisesRegex(ValueError, 'canada'):
                docs.documents(directory)
            self.assertEqual(path.read_bytes(), b'{}')
