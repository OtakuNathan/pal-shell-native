"""Transfer retention compared with the former Python blob/upload tables."""
import random
import unittest
import _pal_shell_runtime as native


class FileTransfersTests(unittest.TestCase):
    def test_legacy_trace_parity(self):
        rng = random.Random(53)
        owner = native.FileTransfers(64)
        blobs, uploads, reserved, limit = {}, {}, 0, 64
        for step in range(2500):
            token = str(rng.randrange(12))
            action = rng.randrange(6)
            if action == 0:
                limit = rng.randrange(96)
                owner.set_limit(limit)
            elif action in (1, 2):
                size = rng.randrange(16)
                data = bytes(rng.randrange(256) for _ in range(size))
                expected = 2 if token in blobs or token in uploads else 1 if reserved + size > limit else 0
                result = owner.begin(token, size, 'digest') if action == 1 else owner.store(token, data)
                self.assertEqual(result, expected)
                if result == 0:
                    reserved += size
                    if action == 1:
                        uploads[token] = (size, bytearray())
                    else:
                        blobs[token] = data
            elif action == 3:
                offset, chunk = rng.randrange(18), b'xx'
                expected = 3
                if token in uploads:
                    size, data = uploads[token]
                    expected = 4 if offset > len(data) or offset + len(chunk) > size else 2 if offset < len(data) and data[offset:offset + len(chunk)] != chunk else 0
                    if expected == 0 and offset == len(data):
                        data.extend(chunk)
                self.assertEqual(owner.append(token, offset, chunk), expected)
            elif action == 4:
                digest = rng.choice(('digest', 'wrong'))
                expected = 3 if token not in uploads else 4 if len(uploads[token][1]) != uploads[token][0] else 5 if digest != 'digest' else 0
                self.assertEqual(owner.finish(token, digest), expected)
                if expected == 0:
                    blobs[token] = bytes(uploads.pop(token)[1])
            else:
                owner.release(token)
                if token in blobs:
                    reserved -= len(blobs.pop(token))
                if token in uploads:
                    reserved -= uploads.pop(token)[0]
            self.assertEqual(owner.reserved(), reserved)
            for token in map(str, range(12)):
                self.assertEqual(owner.read(token, False), blobs.get(token))
                self.assertEqual(owner.read(token, True), bytes(uploads[token][1]) if token in uploads else blobs.get(token))
                self.assertEqual(owner.ready(token), token in uploads and len(uploads[token][1]) == uploads[token][0])

    def test_replacement_failure_preserves_original_and_capacity(self):
        owner = native.FileTransfers(4)
        self.assertEqual(owner.store('old', b'\x00\xffab'), 0)
        self.assertEqual(owner.replace('old', 'new', b'12345'), 1)
        self.assertEqual(owner.read('old', False), b'\x00\xffab')
        self.assertEqual(owner.reserved(), 4)
        self.assertEqual(owner.replace('old', 'new', b'\xff'), 0)
        self.assertIsNone(owner.read('old', False))
        self.assertEqual(owner.read('new', False), b'\xff')
        self.assertEqual(owner.reserved(), 1)

    def test_chunk_bounds_and_digest_failure(self):
        owner = native.FileTransfers(200000)
        self.assertEqual(owner.begin('upload', 131073, 'good'), 0)
        self.assertEqual(owner.append('upload', 0, b'x' * 131073), 4)
        self.assertEqual(owner.append('upload', 0, b'x' * 131072), 0)
        self.assertEqual(owner.append('upload', 131072, b'y'), 0)
        self.assertEqual(owner.finish('upload', 'bad'), 5)
        self.assertIsNone(owner.read('upload', False))
        self.assertEqual(owner.finish('upload', 'good'), 0)
        self.assertEqual(len(owner.chunk('upload', 0)), 131072)
        self.assertEqual(owner.chunk('upload', 131072), b'y')
        self.assertEqual(owner.chunk('upload', 131073), b'')
        self.assertIsNone(owner.chunk('upload', 131074))


if __name__ == '__main__':
    unittest.main()
