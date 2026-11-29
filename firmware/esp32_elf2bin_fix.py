# Works around a crash in verbose ESP32 builds (`pio run -v`) while building firmware.bin:
# "TypeError: unsupported operand type(s) for +: '_Null' and 'str'".
#
# The Arduino framework's build script deepcopies the ElfToBin action to add
# --elf-sha256-offset. Since SCons 4.11 the sentinel for unset action options is an object
# instead of a class, so the copy gets its own sentinel that SCons doesn't recognise as one.
# Verbose builds then print it as the command, and normal builds print an extra
# "Building ... with action:" block. This puts the real sentinel back.
Import("env")

from SCons.Action import _null

if "ElfToBin" in env["BUILDERS"]:
    action = env["BUILDERS"]["ElfToBin"].action
    for name in ("cmdstr", "presub"):
        value = getattr(action, name, None)
        # A copy of the sentinel. With older SCons, where it's a class, this never matches.
        if value is not _null and type(value) is type(_null):
            setattr(action, name, _null)
