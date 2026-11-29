Texture2D<float4> ui : register(t0);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> frame : register(u0);

[numthreads(8, 8, 1)]
void CS(uint3 pixel : SV_DispatchThreadID) {
    uint width, height;
    frame.GetDimensions(width, height);
    if (pixel.x >= width || pixel.y >= height) return;
    float4 overlay = ui.Load(int3(pixel.xy, 0));
    float4 color = frame[pixel.xy];
    frame[pixel.xy] = float4(lerp(color.rgb, overlay.rgb, overlay.a),
                             color.a + (1.0 - color.a) * overlay.a);
}
