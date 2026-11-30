RWTexture2D<uint> bins:register(u0,space1);
[numthreads(128,1,1)] void main(uint3 id:SV_DispatchThreadID) { bins[uint2(id.x,0)]=0; }
