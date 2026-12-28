# The ESP32 firmware builds the Arduino framework from source, because the prebuilt one has
# automatic light sleep turned off. This runs before that and gives it the prebuilt framework's
# own settings, plus the ones in CHANGES. All the files it writes are in .gitignore.
Import("env")

import os
import shutil

CHANGES = {
    "CONFIG_PM_ENABLE": "y",
    "CONFIG_FREERTOS_USE_TICKLESS_IDLE": "y",
    # How long TCP waits before it sends a lost packet again, in ms, until it knows how long
    # answers take. The default is 3000, too slow for a connection that loses many packets.
    "CONFIG_LWIP_TCP_RTO_TIME": "500",
}

project = env.subst("$PROJECT_DIR")
arduino = env.PioPlatform().get_package_dir("framework-arduinoespressif32")

# ESP-IDF downloads the components listed in the idf_component.yml files only if this is set
os.environ["IDF_COMPONENT_MANAGER"] = "1"

# The build only looks for partition tables in the project
partitions = env.GetProjectOption("board_build.partitions")
shutil.copyfile(os.path.join(arduino, "tools", "partitions", partitions), os.path.join(project, partitions))

lines = []
with open(os.path.join(arduino, "tools", "sdk", "esp32s3", "sdkconfig")) as file:
    for line in file:
        # `CONFIG_X=y` or `# CONFIG_X is not set`
        name = line.lstrip("# ").split("=")[0].split(" ")[0].strip()
        if name.startswith("CONFIG_") and name not in CHANGES:
            lines.append(line)
lines += [f"{name}={value}\n" for name, value in CHANGES.items()]
settings = "".join(lines)

defaults = os.path.join(project, "sdkconfig.defaults")
current = None
if os.path.exists(defaults):
    with open(defaults) as file:
        current = file.read()
if current != settings:
    with open(defaults, "w") as file:
        file.write(settings)
    # Made from the defaults by the first build, and not updated by later ones
    generated = os.path.join(project, "sdkconfig." + env["PIOENV"])
    if os.path.exists(generated):
        os.remove(generated)
