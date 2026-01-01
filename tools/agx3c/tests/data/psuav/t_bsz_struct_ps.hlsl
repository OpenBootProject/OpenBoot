struct s { uint4 u; bool b; };
RWStructuredBuffer<s> b : register(u1);
uint4 main() : SV_Target { uint c, st; b.GetDimensions(c, st); return uint4(c, st, 0, 1); }
