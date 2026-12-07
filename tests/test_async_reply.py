"""Cancellation affects the OS wait, never an accepted native producer."""
import asyncio
import gc
import unittest
import weakref
from pal_shell_worker.async_reply import Reply


class RetainedReplyTests(unittest.IsolatedAsyncioTestCase):
    async def test_cancelled_wait_preserves_result_for_join(self):
        reply = Reply()
        waiter = asyncio.create_task(reply.wait())
        await asyncio.sleep(0)
        waiter.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await waiter
        self.assertTrue(reply.pending)
        self.assertTrue(reply.publish({'receipt': 7}))
        self.assertFalse(reply.publish({'receipt': 8}))
        self.assertEqual(await reply.join(), {'receipt': 7})

    async def test_join_survives_repeated_cancellation(self):
        reply = Reply()
        waiter = asyncio.create_task(reply.join())
        for _ in range(3):
            await asyncio.sleep(0)
            waiter.cancel()
            await asyncio.sleep(0)
            self.assertFalse(waiter.done())
        reply.publish('physical completion')
        self.assertEqual(await waiter, 'physical completion')

    async def test_one_consumer_and_exact_failure(self):
        reply = Reply()
        waiter = asyncio.create_task(reply.wait())
        await asyncio.sleep(0)
        with self.assertRaisesRegex(RuntimeError, 'one presentation consumer'):
            await reply
        failure = ValueError('actual failure')
        reply.publish(failure, True)
        with self.assertRaises(ValueError) as caught:
            await waiter
        self.assertIs(caught.exception, failure)
        self.assertFalse(reply.retire())

    async def test_explicit_retirement_rejects_late_result(self):
        reply = Reply()
        waiter = asyncio.create_task(reply.wait())
        await asyncio.sleep(0)
        self.assertTrue(reply.retire())
        self.assertFalse(reply.publish('late'))
        with self.assertRaises(asyncio.CancelledError):
            await waiter

    async def test_native_payload_cycle_is_collected(self):
        reply = Reply()
        reference = weakref.ref(reply)
        reply.publish(reply)
        del reply
        gc.collect()
        self.assertIsNone(reference())
