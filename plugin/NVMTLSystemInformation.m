#import <Foundation/Foundation.h>
#include <stdlib.h>
#include <string.h>

static NSString *const nvmtl_cuda_report_prefix = @"\n  CUDA 支持：\t";

// System Information gives a slot value's continuation the hanging indent
// of the value column. Reuse the Metal row's attributes to align both columns.
static void nvmtl_layout_cuda_report(NSMutableAttributedString *storage)
{
    NSString *text = [storage.string copy];
    if (![text containsString:nvmtl_cuda_report_prefix]) return;

    static NSRegularExpression *rows;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // Only traverse two-space-indented GPU properties, stopping at
        // section headings and nested display rows.
        rows = [NSRegularExpression regularExpressionWithPattern:
            @"^  [^ \\t\\n][^\\t\\n]*\\t[^\\n]+\\n"
             "(  CUDA 支持：\\t)([0-9]{1,2}\\.[0-9]{1,2}（兼容接口）\\n)"
             "(?:  [^ \\t\\n][^\\t\\n]*\\t[^\\n]*\\n)*?"
             "(  (?=[^\\t\\n]*Metal)[^ \\t\\n][^\\t\\n]*\\t)(Metal [^\\n]+\\n)"
            options:NSRegularExpressionAnchorsMatchLines error:NULL];
    });
    NSArray<NSTextCheckingResult *> *matches =
        [rows matchesInString:text options:0 range:NSMakeRange(0, text.length)];
    if (matches.count == 0) return;

    [storage beginEditing];
    // Start with the last match so each earlier section keeps its offsets.
    for (NSTextCheckingResult *match in matches.reverseObjectEnumerator) {
        NSRange label = [match rangeAtIndex:1], value = [match rangeAtIndex:2];
        NSRange metalLabel = [match rangeAtIndex:3], metalValue = [match rangeAtIndex:4];
        NSMutableAttributedString *row = [[NSMutableAttributedString alloc]
            initWithString:[text substringWithRange:label]
            attributes:[storage attributesAtIndex:metalLabel.location effectiveRange:NULL]];
        [row appendAttributedString:[[NSAttributedString alloc]
            initWithString:[text substringWithRange:value]
            attributes:[storage attributesAtIndex:metalValue.location effectiveRange:NULL]]];
        [storage insertAttributedString:row atIndex:NSMaxRange(metalValue)];
        [storage deleteCharactersInRange:NSUnionRange(label, value)];
    }
    [storage endEditing];
}

static void nvmtl_install_cuda_report_layout(void)
{
    const char *name = getprogname();
    if (!name || strcmp(name, "System Information") ||
        ![NSBundle.mainBundle.bundleIdentifier isEqualToString:@"com.apple.SystemProfiler"]) return;

    // Refer to AppKit's notification by name so other GPU clients do not
    // acquire an AppKit dependency. Finish the report's original edit first.
    [[NSNotificationCenter defaultCenter]
        addObserverForName:@"NSTextStorageDidProcessEditingNotification"
        object:nil queue:nil usingBlock:^(NSNotification *note) {
            if (![NSThread isMainThread]) return;
            NSMutableAttributedString *storage = note.object;
            if (![storage isKindOfClass:NSMutableAttributedString.class] ||
                ![storage.string containsString:nvmtl_cuda_report_prefix]) return;
            dispatch_async(dispatch_get_main_queue(), ^{
                nvmtl_layout_cuda_report(storage);
            });
        }];
}
