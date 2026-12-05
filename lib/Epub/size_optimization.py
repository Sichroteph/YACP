"""Fit the YACP reading libraries in the X3 slot without changing the OTA objects."""

from SCons.Script import DefaultEnvironment, Import

Import("env", "pio_lib_builder")


def link_reading_libraries(target, source, env):
    flags = [flag for flag in env.get("LINKFLAGS", []) if str(flag) != "-fno-lto"]
    env.Replace(LINKFLAGS=flags)
    env.AppendUnique(LINKFLAGS=["-flto=auto"])


if env["PIOENV"] == "tiny":
    # PlatformIO gives each library its own cloned compiler environment.
    # The linker can combine this archive with ordinary CrossPoint objects.
    env.ProcessUnFlags(["-fno-lto"])
    env.AppendUnique(CCFLAGS=["-flto=auto"])
    project = DefaultEnvironment()
    if not project.get("YACP_READING_LTO_LINK"):
        project["YACP_READING_LTO_LINK"] = True
        project.AddPreAction("$PROGPATH", link_reading_libraries)
    print(f"YACP size optimization: {pio_lib_builder.name} objects")
