-keep class io.github.gd182.upscaler.Upscaler { public protected *; }
-keep class io.github.gd182.upscaler.Upscaler$Companion { public protected *; }
-keep class io.github.gd182.upscaler.UpscaleSource { public protected *; }
-keep class io.github.gd182.upscaler.UpscaleSource$Asset { public protected *; }
-keep class io.github.gd182.upscaler.UpscaleSource$LocalFile { public protected *; }
-keep class io.github.gd182.upscaler.UpscaleModel { public protected *; }
-keep class io.github.gd182.upscaler.NcnnModel { public protected *; }
-keep class io.github.gd182.upscaler.QnnModel { public protected *; }
-keep class io.github.gd182.upscaler.UpscaleBackend { public protected *; }
-keep class io.github.gd182.upscaler.UpscaleOptions { public protected *; }
-keep class io.github.gd182.upscaler.InputSize { public protected *; }
-keep class io.github.gd182.upscaler.TensorLayout { public protected *; }
-keep class io.github.gd182.upscaler.ChannelOrder { public protected *; }
-keep class io.github.gd182.upscaler.PixelRange { public protected *; }
-keep class io.github.gd182.upscaler.PixelFormat { public protected *; }
-keep class io.github.gd182.upscaler.YuvColorSpace { public protected *; }
-keep class io.github.gd182.upscaler.YuvUpscaleResult { public protected *; }
-keep class io.github.gd182.upscaler.YuvPlane {
    public <init>(...);
    public int getRowStride();
    public int getPixelStride();
}
-keep class io.github.gd182.upscaler.Yuv420Frame {
    public <init>(...);
    public *** get*();
}

-include consumer-rules.pro
-keep class kotlin.Metadata { *; }
-keepattributes Signature,InnerClasses,EnclosingMethod,RuntimeVisibleAnnotations,RuntimeInvisibleAnnotations,AnnotationDefault
-repackageclasses io.github.gd182.upscaler.internal
