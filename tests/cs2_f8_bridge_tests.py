"""只用合成的 status 回执检查训练场边界，不接触窗口或设备。"""
from pathlib import Path
import contextlib
import io
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import cs2_f8_bridge as bridge


def receipt(humans=1, bots=1, endpoint="loopback:1"):
    return (
        "12/23 18:52:15 [InputService] execing xen_cmd\n"
        f"12/23 18:52:15 Client:  Connected [{endpoint}] [last packet 0.012 sec ago]\n"
        f"12/23 18:52:15 [Client] players  : {humans} humans, {bots} bots (0 max) (unreserved)\n"
        "12/23 18:52:15 [Client] #end\n"
    )


class PrivateStatusTests(unittest.TestCase):
    def check(self, text, *, training=False, ok=True):
        with patch.object(bridge, "exec_cmds", return_value=(ok, text)) as query:
            answer = (bridge.private_status(allow_training_bot=True) if training
                      else bridge.private_status())
            query.assert_called_once_with(["status"])
            return answer

    def test_default_keeps_empty_range(self):
        self.assertTrue(self.check(receipt(bots=0)))
        self.assertFalse(self.check(receipt()))
        self.assertFalse(self.check(receipt(humans=2, bots=0)))

    def test_single_training_bot(self):
        self.assertTrue(self.check(receipt(), training=True))
        self.assertTrue(self.check(receipt(bots=0), training=True))
        self.assertTrue(self.check(receipt().replace("humans, 1 bots", "human, 1 bot"), training=True))

    def test_reject_unsafe_or_ambiguous_status(self):
        for text in (receipt(0), receipt(2), receipt(11), receipt(bots=2), receipt(bots=10),
                     receipt(endpoint="192.0.2.1:27015"), receipt().replace("1 humans", "? humans"),
                     receipt().replace("1 bots", "1 bots2"), receipt().split("#end")[0],
                     receipt().split("\n", 1)[1], receipt() + receipt(2),
                     receipt().replace("#end", "players : 2 humans, 0 bots\n[Client] #end"),
                     receipt() + "12/23 18:52:16 [Client] Disconnecting\n",
                     receipt() + "12/23 18:52:16 Client:  Connected [192.0.2.1:27015]\n"):
            with self.subTest(reply=text):
                self.assertFalse(self.check(text, training=True))
        self.assertFalse(self.check(receipt(), training=True, ok=False))

    def test_command_line(self):
        with patch.object(bridge, "exec_cmds", return_value=(True, receipt())):
            with patch.object(sys, "argv", ["bridge", "--check-private"]):
                self.assertEqual(bridge.main(), 2)
            with patch.object(sys, "argv", ["bridge", "--check-private", "--allow-training-bot"]):
                self.assertEqual(bridge.main(), 0)

    def test_cannot_extend_probe(self):
        for args in ([], ["--check-private", "--tap", "1", "500", "20"], ["--getpos"]):
            with patch.object(sys, "argv", ["bridge", "--allow-training-bot", *args]), \
                 patch.object(bridge, "exec_cmds") as query, patch.object(bridge, "watch_probe") as probe, \
                 contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as caught:
                bridge.main()
            self.assertEqual(caught.exception.code, 2)
            query.assert_not_called()
            probe.assert_not_called()


if __name__ == "__main__":
    unittest.main()
