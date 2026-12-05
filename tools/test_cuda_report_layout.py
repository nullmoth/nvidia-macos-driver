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

static void checkPrivate(NSString *input, NSString *expected, NSString *slot, unsigned version)
{
    NSMutableAttributedString *report = [[NSMutableAttributedString alloc] initWithString:input];
    for (NSUInteger start = 0; start < input.length;) {
        NSRange value = [input rangeOfString:@"Metal 4" options:0 range:NSMakeRange(start,input.length-start)];
        if (value.location == NSNotFound) break;
        [report addAttribute:@"Column" value:@"value" range:value];
        start = NSMaxRange(value);
    }
    nvmtl_insert_cuda_graphics_row(report, @"NVIDIA GeForce RTX 5080", slot, 0x2c02, version);
    NSCAssert([report.string isEqualToString:expected], @"Unexpected private report: %@", report.string);
    if (![input isEqualToString:expected]) {
        NSRange versionText = [report.string rangeOfString:@"12.9（兼容接口）"];
        NSCAssert(versionText.location != NSNotFound, @"CUDA version missing");
        NSCAssert([[report attribute:@"Column" atIndex:versionText.location effectiveRange:NULL]
                         isEqualToString:@"value"], @"CUDA row did not inherit the Metal value attributes");
    }
    nvmtl_insert_cuda_graphics_row(report, @"NVIDIA GeForce RTX 5080", slot, 0x2c02, version);
    NSCAssert([report.string isEqualToString:expected], @"Duplicate CUDA row: %@", report.string);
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

        NSString *pci = @"NVIDIA GeForce RTX 5080：\n  插槽：\tSlot-1\n  设备 ID：\t0x2c02\n  链接状态：\tLink up\n";
        NSString *gpu5080 = @"NVIDIA GeForce RTX 5080：\n\n  插槽：\tSlot-1\n  设备 ID：\t0x2c02\n  Metal 支持：\tMetal 4\n";
        NSString *preamble = @"NVIDIA GeForce RTX 3080：\n  插槽：\tSlot-2\n  设备 ID：\t0x2206\n  Metal 支持：\tMetal 4\n\n";
        NSString *display = [gpu5080 stringByAppendingString:@"  显示器：\n"];
        NSString *graphics = [gpu5080 stringByAppendingFormat:@"%@  显示器：\n", cudaRow];
        checkPrivate(pci, pci, @"Slot-1", 12090);
        checkPrivate(display, graphics, @"Slot-1", 12090);
        checkPrivate(display, display, @"Slot-2", 12090);
        checkPrivate(display, display, @"Slot-1", 0);
        checkPrivate(display, display, @"Slot-1", 12091);
        checkPrivate([preamble stringByAppendingString:display], [preamble stringByAppendingString:graphics], @"Slot-1", 12090);
        NSString *duplicate = [gpu5080 stringByAppendingString:gpu5080];
        checkPrivate(duplicate, duplicate, @"Slot-1", 12090);
        NSString *mixed = [pci stringByAppendingString:preamble];
        checkPrivate(mixed, mixed, @"Slot-1", 12090);

    }
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix="cuda-report-layout-") as directory:
        probe = pathlib.Path(directory) / "test_cuda_report_layout"
        subprocess.run(
            ["xcrun", "clang", "-fobjc-arc", "-framework", "Foundation", "-framework", "IOKit",
             "-I", str(ROOT / "plugin"), "-x", "objective-c", "-", "-o", str(probe)],
            input=SOURCE, text=True, check=True,
        )
        subprocess.run([str(probe)], check=True)
    print("CUDA report layout checks passed")


if __name__ == "__main__":
    main()
