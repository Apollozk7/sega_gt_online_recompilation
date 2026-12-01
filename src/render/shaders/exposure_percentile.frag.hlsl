Texture2D<uint> bins:register(t0,space2);
SamplerState pointSampler:register(s0,space2);
cbuffer Settings:register(b0,space3) { float4 options; }
float main(float4 position:SV_Position,float2 uv:TEXCOORD0):SV_Target0 {
 float total=0; [loop]for(int i=0;i<128;i++) total+=bins.Load(int3(i,0,0));
 // Trim deep shadow pockets (bottom 15%) and specular spikes (top 5%) so dark under-car
 // shadows do not over-expose bright tracks while small highlights do not darken the scene.
 float low=total*.15,high=total*.95,cdf=0,sum=0,weight=0;
 [loop]for(int i=0;i<128;i++) {
  float count=bins.Load(int3(i,0,0)); float kept=max(0,min(cdf+count,high)-max(cdf,low));
  sum+=kept*(-16+(i+.5)*.25);weight+=kept;cdf+=count;
 }
 return weight>0?sum/weight:log2(.13);
}
