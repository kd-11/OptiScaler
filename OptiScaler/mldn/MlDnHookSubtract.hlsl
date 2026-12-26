// MLDN game hooks: a hook set's emissive base taken out of the snapshot (Pragmata: the colour's first pass, its emitters,
// drawn before the lighting adds onto it), where the base was taken this frame (its copy flag). The result is RGBA16F
// (the colour's format may not be writable: Pragmata's RGB9E5). The root signature is embedded; regenerate the header
// with:
//   fxc /nologo /T cs_5_1 /E main /O3 /Vn kMlDnHookSubtractCs /Fh MlDnHookSubtract_cs.h MlDnHookSubtract.hlsl
#define RS "RootConstants(num32BitConstants=1, b0), SRV(t2), DescriptorTable(SRV(t0, numDescriptors=2), UAV(u0))"

cbuffer Params : register(b0)
{
    uint flagOffset;   // the base's copy flag, bytes into the flag buffer
};
Texture2D<float4> snap : register(t0);
Texture2D<float4> base : register(t1);
ByteAddressBuffer flags : register(t2);
RWTexture2D<float4> result : register(u0);

[RootSignature(RS)]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    result.GetDimensions(w, h);
    if (id.x >= w || id.y >= h)
        return;
    float4 s = snap[id.xy];
    if (flags.Load(flagOffset) != 0)
        s.rgb = max(s.rgb - base[id.xy].rgb, 0);
    result[id.xy] = s;
}
