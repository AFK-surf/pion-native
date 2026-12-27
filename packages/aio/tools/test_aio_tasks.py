"""Run with python3 -B tools/test_aio_tasks.py. See also e2e/fibers/debug.sh for both debuggers."""

import struct
import unittest
from unittest.mock import Mock, patch

import aio_tasks
from aio_tasks import Listing, Missing, Program, parent_key, plain, pretty, wait_name


class Core:
    """Two pages of slots, a task and a stack apiece. Offsets differ from those of a real build."""

    layout = 0x100
    text = (0x100000, 0x110000)
    startup = (0, 0)
    windows = apple = False
    arm = True

    def __init__(self, count):
        self.b = bytearray(0x20000)
        self.hole = None
        # Leave room for a global that MinGW may put before the table.
        self.put(self.layout + 32, "8s3Q36I", b"AioList3", 0x200, 0x208, 0x210,
                 256, 256, 8, 9, 256, 2, 4, 32, 0, 8, 16, 0, 8, 16, 24, 0,
                 0, 8, 16, 24, 32, 40, 48, 0, 8, 16, 72, 80, 0, 88, 56, 60, 64, 32, 144, 160)
        self.put(0x200, "QI", 0x1000, count + 1)
        for i in range(1, count + 1):
            t = 0x4000 + 256 * i
            f, s, sp = t + 32, t + 96, t + 192
            self.put(0x1000 + i * 32, "3Q", 512, 2, t)
            self.put(t, "4Q", 256 + i, 0, 0x400, f)
            self.put(f, "7Q", sp, sp, s, t, 0, 0, sp + 32)
            self.put(f + 144, "Q", t)
            # Two tasks at each place. The next frame is the bottom of the stack.
            self.put(sp, "4Q", sp + 16, self.text[0] + 16 * ((i + 1) // 2), 0, self.text[0] + 4)

    def put(self, at, fmt, *args):
        struct.pack_into("<" + fmt, self.b, at, *args)

    def read(self, at, n):
        if at + n > len(self.b) or self.hole is not None and at <= self.hole < at + n:
            raise Missing()
        return bytes(self.b[at:at + n])

    def symbol(self, pc):
        return pc - 3, "pion_pkg_aio_m_Io__sleep"

    def names(self):
        return []


class Tasks(unittest.TestCase):
    def test_limit(self):
        c = Core(203)
        c.put(0x210, "Q", 0x600)
        c.put(0x600, "Q", 0x610)
        c.put(0x610 + 16, "Q", 0x600)
        report = Listing(c).report()
        self.assertTrue(report.startswith("203 tasks wait, 0 run"))
        self.assertEqual(report.count("    2  aio::Io::sleep"), 100)
        self.assertIn("    3  at 2 more places", report)
        self.assertIn("    1  outside of any task: at 1 more place", report)

    def test_holes(self):
        c = Core(130)
        c.hole = 0x1000
        report = Listing(c).report()
        self.assertIn("3 tasks wait, 0 run", report)
        self.assertIn("incomplete", report)
        c.hole = 0x4100 + 192
        report = Listing(c).report()
        self.assertIn("130 tasks wait, 0 run", report)
        self.assertIn("waiting, it cannot be told where", report)

    def test_deep_stack(self):
        # The mapped space above a guard may exceed the 8 MiB a task is promised.
        c = Core(1)
        sp = 0x4100 + 192
        c.put(0x4100 + 32 + 48, "Q", sp + (8 << 20) + 32768)
        report = Listing(c).report()
        self.assertIn("    1  aio::Io::sleep", report)
        self.assertNotIn("incomplete", report)

    def test_wait_names(self):
        for name, want in [
            ("__wrap_pion_sleep_ms", "sleep_ms"),
            ("pion_chan_recv.isra.1", "Channel::recv"),
            ("pion_aio_chan_recv", "aio::Io::take"),
            ("_pion_aio_chan_send.constprop.1", "aio::Io::put"),
            ("__wrap_pion_mutex_lock.part.0", "Mutex::lock"),
            ("pion_aio_group_exit.constprop.3", "aio::Io::group"),
            ("pion_aio_sleep", "aio::Io::sleep"),
            ("wait_for_data", "wait_for_data"),
        ]:
            with self.subTest(name=name):
                self.assertEqual(wait_name(plain(name)), want)

    def test_call(self):
        c = Core(0)
        c.arm = False
        c.text = (0x8000, 0x9000)
        pc = 0x8100
        c.symbol = lambda at: (0x8000, "first")
        for code, want in [
            # An E8 five bytes back belongs to another instruction or to
            # the indirect call itself. One apparent target is inside first.
            ("e8 01 00 ff 13", 0),
            ("ff 94 e8 00 00 00 00", 0),
            ("e8 00 ff ff ff", 0x8000),
            ("e8 ff fe ff ff", None),
            ("e8 01 00 00 00", None),
        ]:
            with self.subTest(code=code):
                c.b[pc - 8:pc] = bytes.fromhex(code).rjust(8, b"\x90")
                self.assertEqual(Program(c).call(pc), want)
        # In a chain the next frame calls the inner function indirectly.
        # An apparent E8 outside the program must not cut off its caller.
        c.b[pc - 5:pc] = bytes.fromhex("e8 01 00 ff 13")
        c.symbol = lambda at: (0x8000, "pion_pkg_demo_fn_worker")
        data = struct.pack("<QQ", 0x2010, pc)
        self.assertEqual(Program(c).chain(data, 0x2000, 0x2000, 0x8200)[0], [pc])
        c.b[pc - 5:pc] = bytes.fromhex("e8 01 00 00 00")
        c.symbol = lambda at: (0, "")  # stripped
        self.assertEqual(Program(c).call(pc), pc + 1)

    def test_main(self):
        # What libc leaves in the frame pointer of main need not be a frame.
        c = Core(0)
        c.text = (0x8000, 0x9000)
        c.symbol = lambda at: (0x8000, "main") if at < 0x8100 else (0x8100, "pion_pkg_demo_fn_main")
        stack = struct.pack("<4Q", 0x2010, 0x8110, 0x2100, 0x8010)
        self.assertEqual(Program(c).chain(stack, 0x2000, 0x2000), ([0x8110], True))

    def test_shared(self):
        # The host also has .text. Only the shared object carries the task table.
        files = """    0x1000 - 0x2000 is .text
    0x3000 - 0x4000 is .text in /some other library.so
    0x5000 - 0x6000 is .text in /opt/My App/libtasks.so
    0x7000 - 0x7100 is .text.startup in /opt/My App/libtasks.so
    0x8000 - 0x80b0 is .aiotask in /opt/My App/libtasks.so
"""
        with patch.object(aio_tasks, "gdb", create=True) as gdb:
            gdb.execute.return_value = files
            inferior = gdb.selected_inferior.return_value
            inferior.architecture.return_value.name.return_value = "i386:x86-64"
            inferior.threads.return_value = [Mock(is_running=lambda: False)]
            target = aio_tasks.GDB()
            self.assertEqual(target.layout, 0x8000)
            self.assertEqual(target.text, (0x5000, 0x6000))
            self.assertEqual(target.startup, (0x7000, 0x7100))

        with patch.dict("sys.modules", lldb=Mock()) as modules:
            debugger = Mock()
            target = debugger.GetSelectedTarget.return_value
            target.triple = "x86_64-pc-linux-gnu"
            target.GetProcess.return_value.GetState.return_value = modules["lldb"].eStateStopped
            host, lib = Mock(), Mock()
            host.FindSection.return_value = None
            target.module_iter.return_value = iter((host, lib))
            code, init, table = Mock(), Mock(), Mock()
            lib.FindSection.side_effect = {".text": code, ".text.startup": init, ".aiotask": table}.get
            init.GetLoadAddress.return_value = 0x7000
            init.GetByteSize.return_value = 0x100
            code.GetLoadAddress.return_value = 0x5000
            code.GetByteSize.return_value = 0x1000
            table.GetLoadAddress.return_value = 0x8000
            image = aio_tasks.LLDB(debugger)
            self.assertIs(image.module, lib)
            self.assertEqual(image.layout, 0x8000)
            self.assertEqual(image.text, (0x5000, 0x6000))
            self.assertEqual(image.startup, (0x7000, 0x7100))

    def test_x86(self):
        # A Pion frame above C code, with a call to the Pion main above it.
        # On Windows only the stack distances lead from one to the next.
        for windows in (False, True):
            with self.subTest(windows=windows):
                c = Core(1)
                c.arm = False
                c.windows = windows
                c.text = (0x8000, 0x9000)
                names = {0x8000: "pion_chan_recv", 0x8100: "pion_pkg_demo_fn_read",
                         0x8200: "pion_pkg_demo_fn_main", 0x8300: "main"}
                c.symbol = lambda at: (at & ~255, names[at & ~255])
                for fn in (0x8100, 0x8200, 0x8300):
                    # sub rsp, 40 on Windows, push rbp and mov rbp, rsp elsewhere.
                    c.put(fn, "4s", bytes.fromhex("48 83 ec 28" if windows else "55 48 89 e5"))
                    c.put(fn + 11, "Bi", 0xe8, -0x110)
                sp = 0x6000
                stride = 48 if windows else 16
                top = sp + 3 * stride
                c.put(0x4120, "Q", sp)
                c.put(0x4120 + 48, "Q", top)
                c.put(sp, "2Q", 0x8110, sp + stride + 8)
                c.put(sp + stride, "2Q", 0x8210, top + 128)
                c.put(sp + 2 * stride, "Q", 0x8310)
                report = Listing(c).report()
                self.assertIn("Channel::recv\n       demo::read +0x10\n       demo::main +0x10", report)
                self.assertNotIn("...", report)
                # Old return addresses look like frames, but the calls lead to the wrong functions.
                old = sp - 2 * stride
                c.put(0x4120, "Q", old)
                c.put(old, "2Q", 0x8210, old + stride + 8)
                c.put(old + stride, "2Q", 0x8110, sp + 8)
                self.assertEqual(Listing(c).report(), report)
                # A host can rename the wrapper with --entry-symbol.
                names[0x8300] = "begin_demo"
                self.assertNotIn("...", Listing(c).report())
                # lld can keep the wrapper in a different section.
                c.text, c.startup = (0x8000, 0x82a0), (0x8300, 0x8400)
                self.assertNotIn("...", Listing(c).report())
                self.assertFalse(Program(c).in_code(0x82e0))
                # The outer return address is gone. Do still mark a short stack.
                c.put(sp + 2 * stride, "Q", 0)
                self.assertIn("demo::main +0x10\n       ...", Listing(c).report())

    def test_signed(self):
        c = Core(1)
        c.apple = True
        c.stubs = (0, 0)
        c.put(0x4100 + 192 + 8, "Q", (0xabcd << 48) | (c.text[0] + 16))
        self.assertIn("1  aio::Io::sleep", Listing(c).report())

    def test_closing(self):
        c = Core(4)
        c.put(0x1000 + 32, "Q", 512 | 256)
        c.put(0x4200 + 24, "Q", 0)  # There is no fiber yet, but one is due.
        c.put(0x400, "I", 4)
        for task in (0x4300, 0x4400):
            c.put(task + 16, "2Q", 0x500, 0)
        report = Listing(c).report()
        self.assertIn("0 tasks wait, 0 run", report)
        self.assertIn("2  a thread each", report)
        self.assertNotIn("incomplete", report)

    def test_stub(self):
        c = Core(0)
        c.apple = True
        c.text = (0x8000, 0x9000)
        c.stubs = (0x9010, 0x9100)
        c.symbol = lambda at: (0x9010, "pion_chan_recv") if at == 0x9010 else (0x8000, "pion_pkg_demo_fn_receive")
        c.put(0x8008, "I", 0x94000000 | (0x9010 - 0x8008) // 4)
        self.assertEqual(Program(c).lines((0x800c,)), ["Channel::recv", "demo::receive +0xc"])
        c.arm = False
        c.put(0x8007, "Bi", 0xe8, 0x9010 - 0x800c)
        self.assertEqual(Program(c).lines((0x800c,)), ["Channel::recv", "demo::receive +0xc"])

    def test_wait_in_aio_closure(self):
        c = Core(0)
        c.text = (0x8000, 0x9000)
        parent = "pion_pkg_aio_m_Io__all__mono_Int_Int"
        caller = "pion_clo_" + parent_key(parent) + "_0"
        c.names = lambda: [parent]
        c.symbol = lambda at: (0x8400, "pion_chan_recv") if at == 0x8400 else (0x8000, caller)
        c.put(0x8008, "I", 0x94000000 | (0x8400 - 0x8008) // 4)
        self.assertEqual(Program(c).lines((0x800c,)), ["Channel::recv", "aio::Io::all[Int, Int], closure 1 +0xc"])

    def test_no_pion_frames(self):
        c = Core(1)
        c.put(0x210, "Q", 0x600)
        c.put(0x600, "Q", 0x800)
        c.put(0x610, "3Q", 0x900, 0x900, 0x600)
        c.put(0x4100 + 32 + 40, "Q", 0x700)
        c.put(0x700, "Q", c.text[0] + 8)
        c.symbol = lambda at: (at, "pion_pkg_demo_fn_start" if at == c.text[0] + 8 else "in_c")
        report = Listing(c).report()
        self.assertIn("waiting, it cannot be told where, began in demo::start", report)
        self.assertNotIn("outside of any task", report)
        self.assertNotIn("incomplete", report)
        c.hole = 0x4100 + 192
        self.assertIn("incomplete", Listing(c).report())

    def test_missing_chunk(self):
        c = Core(130)
        c.put(0x200, "Q", 0)
        # No valid memory at address zero, even in this artificial core.
        read = c.read

        def nonzero(at, n):
            self.assertNotEqual(at, 0)
            return read(at, n)

        c.read = nonzero
        self.assertIn("incomplete", Listing(c).report())

    def test_changes(self):
        c = Core(8)
        c.put(0x4100, "Q", 1)                  # another generation
        c.put(0x4200 + 8, "Q", 1)              # over
        c.put(0x4300 + 32 + 24, "Q", 0)        # another owner
        c.put(0x4400 + 24, "Q", 0)             # a thread
        c.put(0x4500 + 32 + 32, "Q", 1)        # not begun
        c.put(0x4600 + 96, "Q", 0x4600 + 32)   # current
        c.put(0x4700 + 96 + 88, "Q", 0x700)    # switching
        c.put(0x700, "Q", 0x4700)
        report = Listing(c).report()
        self.assertIn("1 task waits, 1 runs, 1 has not begun, 1 switching", report)
        self.assertIn("1  a thread of its own", report)

    def test_moving(self):
        c = Core(5)
        # The first has stopped on this thread. The second keeps another one
        # for itself (`nth == NUMBERS`). The third has just moved (`nth == 0`),
        # and the last two stopped on another thread or have no thread number.
        for i, (nth, number) in enumerate([(35, 3), (32, 3), (0, 3), (35, 4), (33, 0)], 1):
            t = 0x4000 + 256 * i
            c.put(t + 32 + 56, "II", 1, nth)
            c.put(t + 96 + 64, "I", number)
        report = Listing(c).report()
        self.assertIn("1 task waits, 1 runs, 3 switching", report)
        self.assertIn("    1  aio::Io::sleep", report)
        self.assertNotIn("incomplete", report)

    def test_first_switch(self):
        c = Core(0)
        s = 0x600
        f, sp = s + 16, 0x900
        c.put(0x210, "Q", s)
        c.put(s, "Q", 0x800)
        c.put(s + 88, "Q", 0x700)
        c.put(f, "3Q", sp, sp, s)
        c.put(sp, "4Q", sp + 16, c.text[0] + 16, 0, c.text[0] + 4)
        # cur has already changed, but fiber_jump has yet to save the
        # caller's stack. It still looks just like the last time it waited.
        self.assertIn("outside of any task: switching", Listing(c).report())
        c.put(0x700, "Q", 0x500)
        self.assertIn("outside of any task: aio::Io::sleep", Listing(c).report())
        # The idler has no task either.
        c.put(0x700, "Q", 0)
        c.put(s, "Q", s + 160)
        self.assertIn("outside of any task: aio::Io::sleep", Listing(c).report())

    def test_version(self):
        c = Core(0)
        c.put(c.layout + 32, "8s", b"AioList0")
        with self.assertRaises(ValueError):
            Listing(c)

    def test_closures(self):
        name = "pion_clo_h6cfac7d882c3af4f99c2b100d4b68a5b"
        self.assertEqual(pretty(name, {}), "a closure h6cfac7d8")
        self.assertEqual(pretty(name[:-1] + "g", {}), "a closure")
        self.assertEqual(pretty("pion_clo_h6cfac7d8", {}), "a closure")
        self.assertEqual(pretty("pion_clo_1000abcd_0", {}), "a closure")
        parents = {"1000abcd": "pion_pkg_test_fn_run", "2000abcd": "pion_clo_1000abcd_0"}
        self.assertEqual(pretty("pion_clo_2000abcd_2", parents), "test::run, closure 1.3")

    def test_names(self):
        self.assertEqual(pretty("pion_pkg_0L12__xe8_xaf_xbb_fn_read", {}), "读::read")
        self.assertEqual(pretty("pion_pkg_aio_m_Io__take__mono_Int", {}), "aio::Io::take[Int]")

        for suffix, label in [
            ("impl_Show_Point_to_string", "Show for Point::to_string"),
            ("impl_0_0P4_Show_N5_Point_M10_to_ustring", "Show for Point::to_string"),
            ("builtin_eq_0P4_draw_N5_Point", "Eq for draw::Point::eq"),
            ("m_0P5_Point_N4_move", "Point::move"),
        ]:
            self.assertEqual(pretty("pion_pkg_test_" + suffix, {}), "test::" + label)


if __name__ == "__main__":
    unittest.main()
