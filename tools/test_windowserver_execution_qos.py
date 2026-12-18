from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / "plugin/NVMTLEventSync.m").read_text()
start = source.index("static dispatch_queue_attr_t nvmtl_execution_queue_attributes(")
end = source.index("static void nvmtl_pump_buffers(void)", start)
helper = source[start:end]

program = r'''
#import <dispatch/dispatch.h>
#include <assert.h>
#include <stdio.h>

static dispatch_queue_attr_t nvmtl_execution_queue_attributes(const char *process);
'''

checks = r'''
int main(void) {
    dispatch_queue_t window_server =
        dispatch_queue_create("test.windowserver", nvmtl_execution_queue_attributes("WindowServer"));
    dispatch_queue_t application =
        dispatch_queue_create("test.application", nvmtl_execution_queue_attributes("Application"));
    qos_class_t window_server_qos = dispatch_queue_get_qos_class(window_server, NULL);
    qos_class_t application_qos = dispatch_queue_get_qos_class(application, NULL);
    assert(window_server_qos == QOS_CLASS_USER_INTERACTIVE);
    assert(application_qos == QOS_CLASS_UNSPECIFIED);
    puts("PASS: WindowServer execution uses user-interactive QoS");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory)
    (path / "test.m").write_text(program + helper + checks)
    executable = path / "test"
    subprocess.run(
        ["clang", "-fobjc-arc", str(path / "test.m"), "-framework", "Foundation", "-o", str(executable)],
        check=True,
    )
    subprocess.run([str(executable)], check=True)
