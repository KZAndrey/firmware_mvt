"""Register before PlatformIO builds source objects (pre extra script)."""
import os
Import("env")

def mvt_tls_read_no_lto(build_env, node):
    adapter_env = build_env.Clone()
    adapter_env.Append(CCFLAGS=["-fno-lto"])
    if os.environ.get("MVT_WSS_NETWORK_OBSERVER") == "1":
        adapter_env.AppendUnique(CPPDEFINES=[("MVT_WSS_NETWORK_OBSERVER", 1)])
    return adapter_env.Object(node)

env.AddBuildMiddleware(mvt_tls_read_no_lto, "*MvtTlsRead.cpp")
