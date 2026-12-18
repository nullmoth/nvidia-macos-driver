#!/usr/bin/env python3
"""Exercise the optional CUDA row layout without System Information or a GPU."""

import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = r'''
#import "NVMTLSystemInformation.m"

static NSString *const cudaRow = @"  CUDA 支持：\t12.9（兼容接口）\n";
static NSString *const metalRow = @"  Metal Support:\tMetal 4\n";

static void check(NSString *input, NSString *expected)
{
    NSMutableAttributedString *report = [[NSMutableAttributedString alloc] initWithString:input];
    NSString *column = @"TestColumn";
    for (NSUInteger offset = 0; offset < input.length;) {
        NSRange row = [input rangeOfString:metalRow options:0
                                     range:NSMakeRange(offset, input.length - offset)];
        if (row.location == NSNotFound) break;
        NSUInteger tab = [metalRow rangeOfString:@"\t"].location;
        [report addAttribute:column value:@"label" range:NSMakeRange(row.location, tab + 1)];
        [report addAttribute:column value:@"value"
                       range:NSMakeRange(row.location + tab + 1, row.length - tab - 1)];
        offset = NSMaxRange(row);
    }

    nvmtl_layout_cuda_report(report);
    NSCAssert([report.string isEqualToString:expected], @"Unexpected report: %@", report.string);
    if (![input isEqualToString:expected]) {
        for (NSUInteger offset = 0; offset < expected.length;) {
            NSRange row = [expected rangeOfString:cudaRow options:0
                                             range:NSMakeRange(offset, expected.length - offset)];
            if (row.location == NSNotFound) break;
            NSUInteger value = row.location + [cudaRow rangeOfString:@"\t"].location + 1;
            NSCAssert([[report attribute:column atIndex:row.location effectiveRange:NULL]
                       isEqual:@"label"], @"CUDA label did not inherit Metal formatting");
            NSCAssert([[report attribute:column atIndex:value effectiveRange:NULL]
                       isEqual:@"value"], @"CUDA version did not inherit Metal formatting");
            offset = NSMaxRange(row);
        }
    }

    nvmtl_layout_cuda_report(report);
    NSCAssert([report.string isEqualToString:expected], @"Repeated layout changed the report");
}

int main(void)
{
    @autoreleasepool {
        NSString *gpu = @"GPU A:\n  插槽:\tSlot-1\n";
        NSString *other = @"GPU B:\n  Slot:\tPCIe 2\n";
        NSString *property = @"  VRAM:\t10 GB\n  Feature:\tMetal FX\n";
        NSString *withCUDA = [NSString stringWithFormat:@"%@%@%@%@", gpu, cudaRow, property, metalRow];
        NSString *reordered = [NSString stringWithFormat:@"%@%@%@%@", gpu, property, metalRow, cudaRow];
        check(withCUDA, reordered);
        check([NSString stringWithFormat:@"%@\n%@%@%@", withCUDA, other, cudaRow, metalRow],
              [NSString stringWithFormat:@"%@\n%@%@%@", reordered, other, metalRow, cudaRow]);

        NSString *withoutMarker = [gpu stringByAppendingString:metalRow];
        check(withoutMarker, withoutMarker);

        NSString *separate = [NSString stringWithFormat:@"%@%@\n%@%@", gpu, cudaRow, other, metalRow];
        check(separate, separate);

        NSString *nested = [NSString stringWithFormat:@"%@%@  Displays:\n    Test:\tMetal 4\n", gpu, cudaRow];
        check(nested, nested);
    }
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix="cuda-report-layout-") as directory:
        probe = pathlib.Path(directory) / "test_cuda_report_layout"
        subprocess.run(
            ["xcrun", "clang", "-fobjc-arc", "-framework", "Foundation",
             "-I", str(ROOT / "plugin"), "-x", "objective-c", "-", "-o", str(probe)],
            input=SOURCE, text=True, check=True,
        )
        subprocess.run([str(probe)], check=True)
    print("CUDA report layout checks passed")


if __name__ == "__main__":
    main()
