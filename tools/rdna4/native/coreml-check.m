// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet contributors
//
// Compile a small convolution model at runtime and compare every CoreML compute-unit
// configuration over repeated predictions on the installed GPU stack.
#import <CoreML/CoreML.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

static const NSInteger kInputWidth = 8;
static const NSInteger kInputHeight = 8;
static const double kMaxAbsTolerance = 5e-3;

static void fail(NSString *message) {
    fprintf(stderr, "COREML_CHECK_FAIL %s\n", message.UTF8String);
    exit(1);
}

static MLMultiArray *makeInput(NSInteger channels, NSError **error) {
    MLMultiArray *array = [[MLMultiArray alloc] initWithShape:@[ @(channels), @(kInputHeight), @(kInputWidth) ]
                                                     dataType:MLMultiArrayDataTypeFloat32
                                                        error:error];
    if (!array) return nil;
    for (NSInteger c = 0; c < channels; c++) {
        for (NSInteger y = 0; y < kInputHeight; y++) {
            for (NSInteger x = 0; x < kInputWidth; x++) {
                float value = (float)(sin((double)(x * 7 + y * 3 + c)) * 0.75 +
                                      cos((double)(x - y + c * 0.5)) * 0.25);
                array[@[ @(c), @(y), @(x) ]] = @(value);
            }
        }
    }
    return array;
}

static NSArray<NSNumber *> *runOnce(MLModel *model, MLMultiArray *input, NSError **error) {
    MLDictionaryFeatureProvider *features = [[MLDictionaryFeatureProvider alloc]
        initWithDictionary:@{ @"input" : [MLFeatureValue featureValueWithMultiArray:input] }
                     error:error];
    if (!features) return nil;
    id<MLFeatureProvider> prediction = [model predictionFromFeatures:features error:error];
    if (!prediction) return nil;
    MLMultiArray *output = [prediction featureValueForName:@"output"].multiArrayValue;
    if (!output) {
        if (error) *error = [NSError errorWithDomain:@"garnet.coreml" code:1
                                           userInfo:@{ NSLocalizedDescriptionKey : @"output feature is not a multi-array" }];
        return nil;
    }
    NSMutableArray<NSNumber *> *values = [NSMutableArray arrayWithCapacity:output.count];
    for (NSInteger i = 0; i < output.count; i++) {
        double value = output[i].doubleValue;
        if (!isfinite(value)) {
            if (error) *error = [NSError errorWithDomain:@"garnet.coreml" code:2
                                               userInfo:@{ NSLocalizedDescriptionKey : @"output contains a non-finite value" }];
            return nil;
        }
        [values addObject:@(value)];
    }
    return values;
}

static MLModel *loadModel(NSURL *compiled, MLComputeUnits units, id<MTLDevice> device, NSError **error) {
    MLModelConfiguration *configuration = [MLModelConfiguration new];
    configuration.computeUnits = units;
    configuration.preferredMetalDevice = device;
    return [MLModel modelWithContentsOfURL:compiled configuration:configuration error:error];
}

static NSInteger topOne(NSArray<NSNumber *> *values) {
    NSInteger best = 0;
    for (NSInteger i = 1; i < (NSInteger)values.count; i++)
        if (values[i].doubleValue > values[best].doubleValue) best = i;
    return best;
}

static double topMargin(NSArray<NSNumber *> *values) {
    NSInteger best = topOne(values);
    double second = -INFINITY;
    for (NSInteger i = 0; i < (NSInteger)values.count; i++)
        if (i != best) second = fmax(second, values[i].doubleValue);
    return values[best].doubleValue - second;
}

static double maxDifference(NSArray<NSNumber *> *lhs, NSArray<NSNumber *> *rhs) {
    double worst = 0;
    for (NSInteger i = 0; i < (NSInteger)lhs.count; i++)
        worst = fmax(worst, fabs(lhs[i].doubleValue - rhs[i].doubleValue));
    return worst;
}

static NSString *preview(NSArray<NSNumber *> *values) {
    NSMutableString *text = [NSMutableString string];
    for (NSUInteger i = 0; i < values.count && i < 8; i++)
        [text appendFormat:@"%@%.6f", i ? @"," : @"", values[i].doubleValue];
    return text;
}

static NSString *unitName(MLComputeUnits units) {
    switch (units) {
    case MLComputeUnitsCPUOnly: return @"cpuOnly";
    case MLComputeUnitsCPUAndGPU: return @"cpuAndGPU";
    case MLComputeUnitsAll: return @"all";
    default: return @"unknown";
    }
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc != 2 && argc != 4) {
            fprintf(stderr, "usage: coreml-check MODEL.mlmodel [--rounds N]\n");
            return 2;
        }
        NSUInteger rounds = 20;
        if (argc == 4) {
            if (strcmp(argv[2], "--rounds") != 0) {
                fprintf(stderr, "usage: coreml-check MODEL.mlmodel [--rounds N]\n");
                return 2;
            }
            rounds = (NSUInteger)strtoul(argv[3], NULL, 10);
        }
        if (!rounds) fail(@"rounds must be positive");

        NSError *error = nil;
        NSURL *modelURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[1]]];
        NSURL *compiled = [MLModel compileModelAtURL:modelURL error:&error];
        if (!compiled) fail([NSString stringWithFormat:@"compile %@: %@", modelURL.path,
                                                       error.localizedDescription]);
        const char *channels_env = getenv("COREML_CHECK_CHANNELS");
        NSInteger channels = channels_env ? atoi(channels_env) : 1;
        if (channels < 1) fail(@"COREML_CHECK_CHANNELS must be positive");
        MLMultiArray *input = makeInput(channels, &error);
        if (!input) fail([NSString stringWithFormat:@"input: %@", error.localizedDescription]);

        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        const char *metal4 = getenv("GARNET_METAL4");
        printf("coreml-check model=%s device=%s metal4=%s rounds=%lu\n", modelURL.lastPathComponent.UTF8String,
               device.name.UTF8String ?: "unavailable", metal4 ? metal4 : "0", (unsigned long)rounds);

        MLModel *reference = loadModel(compiled, MLComputeUnitsCPUOnly, device, &error);
        if (!reference) fail([NSString stringWithFormat:@"cpuOnly model: %@", error.localizedDescription]);
        NSArray<NSNumber *> *expected = runOnce(reference, input, &error);
        if (!expected) fail([NSString stringWithFormat:@"cpuOnly prediction: %@", error.localizedDescription]);
        NSInteger expectedTop = topOne(expected);
        const BOOL decisiveTop = topMargin(expected) > 1e-3;

        const MLComputeUnits units[] = { MLComputeUnitsCPUOnly, MLComputeUnitsCPUAndGPU, MLComputeUnitsAll };
        for (size_t u = 0; u < sizeof(units) / sizeof(units[0]); u++) {
            MLModel *model = loadModel(compiled, units[u], device, &error);
            if (!model) fail([NSString stringWithFormat:@"%@ model: %@", unitName(units[u]),
                                                        error.localizedDescription]);
            double worst = 0;
            NSArray<NSNumber *> *last = nil;
            for (NSUInteger round = 0; round < rounds; round++) {
                NSArray<NSNumber *> *values = runOnce(model, input, &error);
                if (!values) fail([NSString stringWithFormat:@"%@ round %lu: %@", unitName(units[u]),
                                                             (unsigned long)round,
                                                             error.localizedDescription]);
                if (values.count != expected.count)
                    fail([NSString stringWithFormat:@"%@ round %lu: output has %lu values, expected %lu",
                                                    unitName(units[u]), (unsigned long)round,
                                                    (unsigned long)values.count, (unsigned long)expected.count]);
                double difference = maxDifference(values, expected);
                worst = fmax(worst, difference);
                last = values;
                if (topOne(values) != expectedTop && (decisiveTop || difference > kMaxAbsTolerance))
                    fail([NSString stringWithFormat:@"%@ round %lu: top-1 %ld differs from %ld (max_abs %.6f)\n  cpu=%s\n  gpu=%s",
                                                    unitName(units[u]), (unsigned long)round,
                                                    (long)topOne(values), (long)expectedTop, difference,
                                                    preview(expected).UTF8String, preview(values).UTF8String]);
            }
            if (worst > kMaxAbsTolerance)
                fail([NSString stringWithFormat:@"%@: max abs difference %.6f exceeds %.6f\n  cpu=%s\n  gpu=%s",
                                                unitName(units[u]), worst, kMaxAbsTolerance,
                                                preview(expected).UTF8String, preview(last).UTF8String]);
            printf("coreml-check unit=%s rounds=%lu max_abs=%.6f top1=%ld top1_decisive=%d ok\n",
                   unitName(units[u]).UTF8String, (unsigned long)rounds, worst, (long)expectedTop,
                   decisiveTop ? 1 : 0);
        }
        printf("COREML_CHECK_PASS\n");
        return 0;
    }
}
