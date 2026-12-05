#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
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

// CUDASlotInfo v1.2 publishes metadata on its own service. Apple's PCI
// reporter can then read the original slot name without having to load Metal.
static id nvmtl_report_property(io_registry_entry_t entry, CFStringRef key)
{
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0));
}

static NSString *nvmtl_report_string(id object)
{
    if ([object isKindOfClass:NSString.class]) return object;
    if (![object isKindOfClass:NSData.class]) return nil;
    NSData *data = object;
    if (!data.length || data.length >= 256) return nil;
    return [[NSString alloc] initWithBytes:data.bytes length:strnlen(data.bytes, data.length)
                                  encoding:NSUTF8StringEncoding];
}

static uint32_t nvmtl_report_pci_value(io_registry_entry_t card, CFStringRef key)
{
    id value = nvmtl_report_property(card, key);
    if (![value isKindOfClass:NSData.class] || [value length] != sizeof(uint32_t)) return 0;
    uint32_t result = 0;
    [value getBytes:&result length:sizeof(result)];
    return result;
}

static void nvmtl_insert_cuda_graphics_row(NSMutableAttributedString *storage, NSString *model,
                                         NSString *slot, uint32_t deviceID, unsigned version)
{
    if (!model.length || !slot.length || !deviceID || deviceID > 0xffff ||
        version < 1000 || version >= 100000 || version % 10) return;
    if ([model rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound ||
        [slot rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound) return;
    NSString *text = [storage.string copy];
    NSString *heading = [NSRegularExpression escapedPatternForString:model];
    // Match the GPU heading and an actual Metal Support row in the same block.
    // Verify the reported slot and PCI device ID through their values so this
    // does not depend on the system language of those two labels.
    NSString *pattern = [NSString stringWithFormat:
        @"^(?:\\*\\*)?%@[：:](?:\\*\\*)?[ \\t]*\\n\\n?"
         "((?:  [^ \\t\\n][^\\t\\n]*\\t[^\\n]*\\n)*?)"
         "(  (?=[^\\t\\n]*Metal)[^ \\t\\n][^\\t\\n]*\\t)(Metal [^\\n]+(?:\\n|\\z))", heading];
    NSRegularExpression *rows = [NSRegularExpression regularExpressionWithPattern:pattern
                                        options:NSRegularExpressionAnchorsMatchLines error:NULL];
    NSString *device = [NSString stringWithFormat:@"0x%04x", deviceID];
    NSTextCheckingResult *match = nil;
    for (NSTextCheckingResult *entry in [rows matchesInString:text options:0 range:NSMakeRange(0, text.length)]) {
        NSString *properties = [text substringWithRange:[entry rangeAtIndex:1]];
        BOOL slotMatches = NO;
        BOOL deviceMatches = NO;
        for (NSString *line in [properties componentsSeparatedByString:@"\n"]) {
            NSRange tab = [line rangeOfString:@"\t"];
            if (tab.location == NSNotFound) continue;
            NSString *value = [[line substringFromIndex:NSMaxRange(tab)]
                         stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
            if ([value isEqualToString:slot]) slotMatches = YES;
            if ([value caseInsensitiveCompare:device] == NSOrderedSame) deviceMatches = YES;
        }
        if (slotMatches && deviceMatches) {
            if (match) return;
            match = entry;
        }
    }
    if (!match) return;
    NSRange metalLabel = [match rangeAtIndex:2], metalValue = [match rangeAtIndex:3];
    NSUInteger insertion = NSMaxRange(metalValue);
    NSString *label = @"  CUDA 支持：\t";
    if ([text rangeOfString:label options:NSAnchoredSearch
                  range:NSMakeRange(insertion, text.length - insertion)].location != NSNotFound) return;
    if ([text characterAtIndex:insertion - 1] != '\n') label = [@"\n" stringByAppendingString:label];
    NSString *value = [NSString stringWithFormat:@"%u.%u（兼容接口）\n", version / 1000, version % 1000 / 10];
    NSMutableAttributedString *row = [[NSMutableAttributedString alloc]
        initWithString:label attributes:[storage attributesAtIndex:metalLabel.location effectiveRange:NULL]];
    [row appendAttributedString:[[NSAttributedString alloc]
        initWithString:value attributes:[storage attributesAtIndex:metalValue.location effectiveRange:NULL]]];
    [storage insertAttributedString:row atIndex:insertion];
}

static void nvmtl_read_cuda_graphics_report(NSMutableAttributedString *storage)
{
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("CUDASlotInfo"));
    if (!service) return;
    id report = nvmtl_report_property(service, CFSTR("CUDASlotInfoReport"));
    IOObjectRelease(service);
    if (![report isKindOfClass:NSDictionary.class]) return;
    id registryID = report[@"RegistryID"];
    id version = report[@"Version"];
    if (![registryID isKindOfClass:NSNumber.class] || ![registryID unsignedLongLongValue] ||
        ![version isKindOfClass:NSNumber.class] || [version unsignedLongLongValue] >= 100000) return;
    io_service_t card = IOServiceGetMatchingService(kIOMainPortDefault,
        IORegistryEntryIDMatching([registryID unsignedLongLongValue]));
    if (!card) return;
    if (IOObjectConformsTo(card, "IOPCIDevice") &&
        nvmtl_report_pci_value(card, CFSTR("vendor-id")) == 0x10de) {
        NSString *model = nvmtl_report_string(nvmtl_report_property(card, CFSTR("model")));
        NSString *slot = nvmtl_report_string(nvmtl_report_property(card, CFSTR("AAPL,slot-name")));
        uint32_t deviceID = nvmtl_report_pci_value(card, CFSTR("device-id"));
        nvmtl_insert_cuda_graphics_row(storage, model, slot, deviceID, [version unsignedIntValue]);
    }
    IOObjectRelease(card);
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
                ![storage.string containsString:@"Metal "]) return;
            dispatch_async(dispatch_get_main_queue(), ^{
                if ([storage.string containsString:nvmtl_cuda_report_prefix])
                    nvmtl_layout_cuda_report(storage); // CUDASlotInfo 1.1 graphics-report compatibility
                else
                    nvmtl_read_cuda_graphics_report(storage);
            });
        }];
}
