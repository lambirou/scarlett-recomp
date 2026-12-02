// PS-less slot 86 geometry stream: the mesh stage reads two DWORDs from a
// descriptor-table SRV and emits one triangle. A matching pair writes depth
// 0.5; anything else (including the zero bytes of an empty view) leaves the
// depth at the 1.0 clear.
ByteAddressBuffer source : register(t0);

struct Vertex {
    float4 position : SV_Position;
};

[outputtopology("triangle")]
[numthreads(1, 1, 1)]
void mesh(out vertices Vertex verts[3], out indices uint3 triangles[1]) {
    const uint2 pair = source.Load2(0);
    const float z = pair.x == 0x12345678u && pair.y == 0x9abcdef0u ? 0.5 : 1.0;
    SetMeshOutputCounts(3, 1);
    verts[0].position = float4(-1, -1, z, 1);
    verts[1].position = float4(-1, 3, z, 1);
    verts[2].position = float4(3, -1, z, 1);
    triangles[0] = uint3(0, 1, 2);
}
