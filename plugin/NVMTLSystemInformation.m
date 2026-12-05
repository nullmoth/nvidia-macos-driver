#import <Foundation/Foundation.h>
#include <stdlib.h>
#include <string.h>

// CUDASlotInfo publishes a continuation of the PCI slot value. System
// Information gives continuations the value column's hanging indent, so
// their tab has no remaining stop. Reuse the Metal paragraph's attributes.
static void nvmtl_layout_cuda_report(NSMutableAttributedString *storage)
{
    NSString *text = storage.string;
    if (![text containsString:@"NVIDIA GeForce RTX 3080"] ||
        ![text containsString:@"\n  CUDA 支持：\t"]) return;

    // Require the original slot continuation and a Metal row in the
    // same GPU section. Already formatted rows won't match a second time.
    static NSRegularExpression *rows;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        rows = [NSRegularExpression regularExpressionWithPattern:
            @"^  [^\\t\\n]+\\tSlot-[0-9]+\\n"
             "(  CUDA 支持：\\t)([0-9]{1,2}\\.[0-9]{1,2}（兼容接口）\\n)"
             "(?:  [^\\n]+\\n){0,20}?"
             "(  [^\\n\\t]*Metal[^\\n\\t]*\\t)(Metal [^\\n]+\\n)"
            options:NSRegularExpressionAnchorsMatchLines error:NULL];
    });
    NSTextCheckingResult *match = [rows firstMatchInString:text options:0 range:NSMakeRange(0, text.length)];
    if (!match) return;

    NSRange label = [match rangeAtIndex:1], value = [match rangeAtIndex:2];
    NSRange metalLabel = [match rangeAtIndex:3], metalValue = [match rangeAtIndex:4];
    NSMutableAttributedString *row = [[NSMutableAttributedString alloc]
        initWithString:[text substringWithRange:label]
        attributes:[storage attributesAtIndex:metalLabel.location effectiveRange:NULL]];
    [row appendAttributedString:[[NSAttributedString alloc]
        initWithString:[text substringWithRange:value]
        attributes:[storage attributesAtIndex:metalValue.location effectiveRange:NULL]]];
    [storage beginEditing];
    [storage insertAttributedString:row atIndex:NSMaxRange(metalValue)];
    [storage deleteCharactersInRange:NSUnionRange(label, value)];
    [storage endEditing];
}

static void nvmtl_install_cuda_report_layout(void)
{
    const char *name = getprogname();
    if (!name || strcmp(name, "System Information") ||
        ![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.SystemProfiler"]) return;

    // Use AppKit's public notification by name so other GPU clients do
    // not acquire an AppKit dependency. Finish the original edit first.
    [[NSNotificationCenter defaultCenter]
        addObserverForName:@"NSTextStorageDidProcessEditingNotification"
        object:nil queue:nil usingBlock:^(NSNotification *note) {
            if (![NSThread isMainThread]) return;
            NSMutableAttributedString *storage = note.object;
            if (![storage.string containsString:@"\n  CUDA 支持：\t"]) return;
            dispatch_async(dispatch_get_main_queue(), ^{
                nvmtl_layout_cuda_report(storage);
            });
        }];
}
