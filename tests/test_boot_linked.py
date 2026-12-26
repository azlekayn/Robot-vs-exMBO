"""The linked-image header is one format: link_modules.py writes it, prepare readers parse it.

These tests build the file through the shared writer, so a version or layout change fails here
instead of on a tester's first launch.
"""
import io
import unittest

from paths import ROOT  # noqa: F401  (sys.path for scripts/)
import boot_linked as boot


def linked_file(magic=boot.CURRENT_MAGIC, *, modules=(), segments=((0, 0x1000, 5),),
                bindings=((0, 0x1000, 1),), names=('libc#1#1',), image=b'\xc3' + bytes(0xfff),
                unwind=(0x111, 0x222, 0x333), dt_fini=0x100):
    """A linked image with the same field order as link_modules.py."""
    out = io.BytesIO()
    boot.write_header(out, magic=magic, size=len(image), entry=0, nsegments=len(segments),
                      nrelocs=0, nimports=len(names), flags=1, procparam=0x1234,
                      tls=(0x2000, 0x10, 0x20, 8), modules=modules, unwind=unwind,
                      dt_fini=dt_fini)
    out.write(boot.BINDING_COUNT.pack(len(bindings)))
    for binding in bindings:
        out.write(boot.BINDING.pack(*binding))
    for segment in segments:
        out.write(boot.SEGMENT.pack(*segment))
    for name in names:
        out.write(name.encode().ljust(boot.NAME_SIZE, b'\0'))
    out.write(image)
    return out.getvalue()


class LinkedImageTests(unittest.TestCase):
    def test_g3probe7_round_trips_through_the_shared_writer(self):
        modules = ((0x10000, 0x2000, 0x10010, 0x3000, 0x40, 0x20, 1, 0x110, 0x120, 0x30, 0x1f400),)
        data = linked_file(modules=modules)
        self.assertEqual(data[:8], b'G3PROBE7')
        linked = boot.read(data)
        self.assertEqual(linked.modules, modules)
        self.assertEqual(linked.layout.unwind, (0x111, 0x222, 0x333))
        self.assertEqual(linked.layout.dt_fini, 0x100)
        self.assertEqual(linked.layout.version, 7)
        self.assertEqual(boot.module_bases(data), [0x10000])
        self.assertEqual(linked.segments, ((0, 0x1000, 5),))
        self.assertEqual(linked.bindings, ((0, 0x1000, 1),))
        self.assertEqual(linked.names, ('libc#1#1',))
        self.assertEqual(linked.image, b'\xc3' + bytes(0xfff))

    def test_g3probe6_still_parses(self):
        modules = ((0x10000, 0x2000, 0x10010, 0x3000, 0x40, 0x20, 1, 0x110, 0x120, 0x30),)
        data = linked_file(magic=boot.MAGIC6, modules=modules)
        linked = boot.read(data)
        self.assertEqual(linked.magic, b'G3PROBE6')
        self.assertEqual(linked.layout.unwind, (0x111, 0x222, 0x333))
        self.assertIsNone(linked.layout.dt_fini)
        self.assertEqual(linked.layout.version, 6)
        self.assertEqual(boot.module_bases(data), [0x10000])

    def test_g3probe5_still_parses(self):
        modules = ((0x10000, 0x2000, 0x10010, 0x3000, 0x40, 0x20, 1),)
        data = linked_file(magic=boot.MAGIC5, modules=modules)
        linked = boot.read(data)
        self.assertEqual(linked.magic, b'G3PROBE5')
        self.assertIsNone(linked.layout.unwind)
        self.assertIsNone(linked.layout.dt_fini)
        self.assertEqual(boot.module_bases(data), [0x10000])

    def test_unknown_version_names_the_supported_ones(self):
        data = linked_file()
        with self.assertRaisesRegex(boot.BootLinkedError, "unknown linked-image version 'G3PROBE8'"):
            boot.read(b'G3PROBE8' + data[8:])

    def test_truncated_image_is_refused_before_it_is_used(self):
        data = linked_file()
        with self.assertRaisesRegex(boot.BootLinkedError, 'truncated while reading the image'):
            boot.read(data[:-1])

    def test_module_table_must_fit(self):
        data = linked_file(modules=())
        # Claim one module without its record: the module-table read fails.
        broken = bytearray(data)
        broken[96:104] = boot.MODULE_COUNT.pack(1)
        with self.assertRaises(boot.BootLinkedError):
            boot.read(bytes(broken))


if __name__ == '__main__':
    unittest.main()
