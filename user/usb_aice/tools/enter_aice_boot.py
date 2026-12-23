import ctypes as c
import sys

require_ch32x033 = sys.argv[1:] == ['--ch32x033']
if sys.argv[1:] and not require_ch32x033:
    raise SystemExit('Usage: enter_aice_boot.py [--ch32x033]')

class Bus(c.Structure): pass
class Device(c.Structure): pass
Bus._pack_=Device._pack_=1
B,D=c.POINTER(Bus),c.POINTER(Device)
Bus._fields_=[('next',B),('prev',B),('name',c.c_char*512),('device',D)]
Device._fields_=[('next',D),('prev',D),('name',c.c_char*512),('bus',B),('descriptor',c.c_ubyte*18)]
usb=c.CDLL(r'C:\Windows\System32\libusb0.dll')
usb.usb_get_busses.restype=B
usb.usb_open.argtypes=[D]
usb.usb_open.restype=c.c_void_p
usb.usb_close.argtypes=[c.c_void_p]
usb.usb_get_string_simple.argtypes=[c.c_void_p,c.c_int,c.c_void_p,c.c_size_t]
for f in (usb.usb_bulk_write,usb.usb_bulk_read):
    f.argtypes=[c.c_void_p,c.c_int,c.c_void_p,c.c_int,c.c_int]
for f in (usb.usb_claim_interface,usb.usb_release_interface):
    f.argtypes=[c.c_void_p,c.c_int]
usb.usb_strerror.restype=c.c_char_p
usb.usb_init()
usb.usb_find_busses()
usb.usb_find_devices()
bus=usb.usb_get_busses()
found=[]
while bus:
    device=bus.contents.device
    while device:
        if bytes(device.contents.descriptor)[8:12] == bytes.fromhex('fc 1c 00 00'):
            found.append(device)
        device=device.contents.next
    bus=bus.contents.next
if len(found)!=1: raise SystemExit(f'Expected one AICE, found {len(found)}')
if require_ch32x033 and bytes(found[0].contents.descriptor)[12:14] != b'\x30\x03':
    raise SystemExit('AICE lacks the CH32X033 USB upgrade firmware. Use PA7 (PA6 on older Bootloader firmware) and -BootMode once.')
handle=usb.usb_open(found[0])
if not handle: raise SystemExit(usb.usb_strerror())
try:
    name=c.create_string_buffer(128)
    index=found[0].contents.descriptor[15]
    if usb.usb_get_string_simple(handle,index,name,len(name)) <= 0 or name.value != b'AndeShape AICE':
        raise SystemExit('Device is not the AICE prototype')
    if usb.usb_claim_interface(handle,0) < 0:
        raise SystemExit(usb.usb_strerror())
    try:
        request=c.create_string_buffer(b'\x80BOOT\x01')
        if usb.usb_bulk_write(handle,2,request,6,1500) != 6:
            raise SystemExit(f'BOOT write failed: {usb.usb_strerror()!r}')
        reply=c.create_string_buffer(2)
        if usb.usb_bulk_read(handle,0x83,reply,2,1500) != 2 or reply.raw != b'\x80\x00':
            key = 'PA7 (PA6 on older Bootloader firmware)' if require_ch32x033 else 'PA7'
            raise SystemExit(f'BOOT was not acknowledged. For an older firmware, use {key} and -BootMode.')
    finally:
        usb.usb_release_interface(handle,0)
finally:
    usb.usb_close(handle)
