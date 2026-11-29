# Extra script for the -ota environments in platformio.ini. The firmware's OTA password is
# its camera key, so log in to the board with the key from data/key.
import sys
from os.path import join

Import("env")

uploading = bool({"upload", "uploadfs"} & set(COMMAND_LINE_TARGETS))

def fail(message):
    sys.stderr.write("Error: %s\n" % message)
    env.Exit(1)

key_path = join(env.subst("$PROJECT_DATA_DIR"), "key")
try:
    with open(key_path) as key_file:
        # The firmware trims the first line the same way
        key = key_file.readline().strip()
except FileNotFoundError:
    key = ""

if key:
    env.Append(UPLOADERFLAGS=["--auth=" + key])
elif uploading:
    fail("%s is missing or empty. It holds the camera key, which is the password for OTA "
         "uploads." % key_path)

# Otherwise espota.py takes the next flag as the address
if uploading and not env.subst("$UPLOAD_PORT"):
    fail("Pass the board with --upload-port: camera-<cameraId>.local or its IP address.")
