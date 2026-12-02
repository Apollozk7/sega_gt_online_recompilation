RWByteAddressBuffer bins:register(u0,space1);
[numthreads(128,1,1)] void main(uint3 id:SV_DispatchThreadID) { bins.Store(id.x*4u,0u); }
