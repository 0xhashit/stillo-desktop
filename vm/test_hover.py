"""Offline checks for QMP tablet motion and GTK hover timing summaries."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import runpy
import unittest
from unittest.mock import Mock

CHECK = runpy.run_path(str(Path(__file__).with_name("check-hover")))


def timing_data(count=100, slow=0, gap=False, present=True, interval=16667):
    rows = []
    for i in range(count):
        ts = 1000000 + interval * (i + int(gap and i >= count // 2))
        rows.append(f"1 {4001 if i < slow else 4000} {ts} {ts if present else 0} 16667 {ts} {i}")
    return "\n".join(rows)


class Hover(unittest.TestCase):
    def test_guest_script_compiles(self):
        compile(CHECK["PROBE"], "<guest>", "exec")

    def test_real_tablet_events_without_clicks(self):
        qmp = Mock()
        CHECK["pointer"](qmp, 0, 719, 1280, 720)
        qmp.assert_called_once_with("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": 0}},
            {"type": "abs", "data": {"axis": "y", "value": 32767}},
        ]})

    def test_return_pointer_to_center_if_input_fails(self):
        qmp = Mock(side_effect=[RuntimeError("USB tablet disconnected"), None])
        with self.assertRaisesRegex(RuntimeError, "USB tablet"):
            CHECK["sweep"](qmp, 48, 17, 1280, 720)
        self.assertEqual(qmp.call_count, 2)
        events = qmp.call_args.args[1]["events"]
        self.assertEqual([ev["data"]["value"] for ev in events],
                         [round(32767 * 640 / 1279), round(32767 * 360 / 719)])

    def test_percentile_boundary(self):
        with redirect_stdout(io.StringIO()) as output:
            CHECK["report"](timing_data(slow=5), 60000, 200)
            self.assertIn("p95 4.000 ms", output.getvalue())
            with self.assertRaisesRegex(RuntimeError, "budget"):
                CHECK["report"](timing_data(slow=6), 60000, 200)

    def test_missing_presentation_is_not_a_zero_gap_result(self):
        with redirect_stdout(io.StringIO()) as output:
            CHECK["report"](timing_data(present=False), 0, 200)
            self.assertIn("GDK presentation: unavailable", output.getvalue())
            with self.assertRaisesRegex(RuntimeError, "budget"):
                CHECK["report"](timing_data(gap=True, present=False), 0, 200)
            self.assertIn("GTK paint: 1/99", output.getvalue())

    def test_actual_gap_and_missing_feedback(self):
        with redirect_stdout(io.StringIO()) as output:
            with self.assertRaisesRegex(RuntimeError, "budget"):
                CHECK["report"](timing_data(gap=True), 60000, 200)
            self.assertIn("GDK presentation: 1/99", output.getvalue())
        # A missing presentation timestamp breaks adjacency in both directions.
        self.assertEqual(CHECK["gaps"]([1, 0, 50000, 66667], lambda x: x, 16667), (0, 1))

    def test_idle_and_coalesced_ticks_break_paint_adjacency(self):
        rows = timing_data().splitlines()
        for index, flips in ((10, 0), (60, 2)):
            row = rows[index].split()
            row[:4] = [str(flips), "-1", "0", "0"]
            rows[index] = " ".join(row)
        with redirect_stdout(io.StringIO()) as output:
            CHECK["report"]("\n".join(rows), 60000, 100)
            self.assertIn("1 idle ticks, 1 hover ticks without paint", output.getvalue())
            self.assertIn("1 extra crossings", output.getvalue())
            self.assertIn("GTK clock: 0/99", output.getvalue())
            self.assertIn("GTK paint: 0/95", output.getvalue())
            self.assertIn("GDK presentation: 0/95", output.getvalue())

    def test_native_rate_adds_a_separate_gate(self):
        with redirect_stdout(io.StringIO()) as output:
            CHECK["report"](timing_data(), 75000, 100)
            self.assertIn("25 ticks short", output.getvalue())
            with self.assertRaisesRegex(RuntimeError, "budget"):
                CHECK["report"](timing_data(), 75000, 100, native=True)
            CHECK["report"](timing_data(interval=13333), 75000, 100, native=True)

    def test_no_single_long_interval_but_sustained_slow_cadence(self):
        with redirect_stdout(io.StringIO()), self.assertRaisesRegex(RuntimeError, "budget"):
            CHECK["report"](timing_data(interval=20000), 60000, 100)

    def test_incomplete_feedback_cannot_hide_a_late_paint(self):
        rows = timing_data().splitlines()
        row = rows[60].split()
        row[2], row[3] = str(int(row[2]) + 10000), "0"
        rows[60] = " ".join(row)
        with redirect_stdout(io.StringIO()) as output:
            with self.assertRaisesRegex(RuntimeError, "budget"):
                CHECK["report"]("\n".join(rows), 60000, 100)
            self.assertIn("1 missing", output.getvalue())
            self.assertIn("GDK presentation: 0/97", output.getvalue())

    def test_reject_incomplete_or_stale_probe(self):
        rows = timing_data().splitlines()
        del rows[20]
        for data in ("\n".join(rows), "1 120 12345 0 16667"):
            with self.assertRaisesRegex(RuntimeError, "hover"):
                CHECK["report"](data, 60000, 100)

    def test_unthrottled_virtual_feedback_is_flagged(self):
        with redirect_stdout(io.StringIO()) as output:
            CHECK["report"](timing_data(interval=500), 60000, 100)
            self.assertIn("Observed feedback rate: 2000.00 Hz", output.getvalue())
            self.assertIn("cannot establish scanout", output.getvalue())

    def test_missing_layout_and_crossings_fail(self):
        for data in ("", timing_data(count=39), timing_data().replace("1 4000 ", "0 4000 "),
                     timing_data().replace("1 4000 ", "1 -1 ")):
            with self.subTest(data=data[:20]), self.assertRaisesRegex(RuntimeError, "hover"):
                CHECK["report"](data, 60000, 200)


if __name__ == "__main__":
    unittest.main()
