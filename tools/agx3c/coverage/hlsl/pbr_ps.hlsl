// own: simple Cook-Torrance PBR pixel shader with one directional light
cbuffer Frame : register(b0) { float3 camPos; float pad0; float3 lightDir; float pad1; float3 lightColor; float pad2; };
cbuffer Mat : register(b1) { float3 albedo; float metallic; float roughness; float3 pad3; };
struct PSIn { float4 pos : SV_Position; float3 wpos : TEXCOORD0; float3 nrm : TEXCOORD1; };
static const float PI = 3.14159265;
float D_GGX(float NoH, float a) { float a2 = a * a; float d = NoH * NoH * (a2 - 1.0) + 1.0; return a2 / (PI * d * d); }
float G_Smith(float NoV, float NoL, float r) { float k = (r + 1) * (r + 1) / 8.0; return (NoV / (NoV * (1 - k) + k)) * (NoL / (NoL * (1 - k) + k)); }
float3 F_Schlick(float3 f0, float VoH) { return f0 + (1 - f0) * pow(1 - VoH, 5.0); }
float4 PSMain(PSIn i) : SV_Target
{
    float3 N = normalize(i.nrm), V = normalize(camPos - i.wpos), L = normalize(-lightDir), H = normalize(V + L);
    float NoL = saturate(dot(N, L)), NoV = saturate(dot(N, V)) + 1e-4, NoH = saturate(dot(N, H)), VoH = saturate(dot(V, H));
    float3 f0 = lerp(0.04.xxx, albedo, metallic);
    float3 F = F_Schlick(f0, VoH);
    float3 spec = D_GGX(NoH, roughness) * G_Smith(NoV, NoL, roughness) * F / (4 * NoV * NoL + 1e-4);
    float3 diff = (1 - F) * (1 - metallic) * albedo / PI;
    float3 c = (diff + spec) * lightColor * NoL + 0.03 * albedo;
    return float4(pow(c, 1.0 / 2.2), 1);
}
