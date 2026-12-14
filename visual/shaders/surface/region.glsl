// The cell a thread works on: kernels run over one level's rectangle at a
// time (fluid/surface_layer.cxx: only where liquid is or may arrive), given
// by the push constants every per-cell surface kernel declares:
//   layout(push_constant) uniform Push {
//       ivec4 region; // x, y the rectangle's first cell (i, j); z its width; w its cells
//       uvec4 pass;   // x level, y substep, z dt (float bits), w 0
//   } p;
// False past the rectangle's last cell.
bool regionCell(out uint index, out uint level, out ivec2 c) {
    uint t = gl_GlobalInvocationID.x;
    level = p.pass.x;
    if (t >= uint(p.region.w)) {
        index = 0u;
        c = ivec2(0);
        return false;
    }
    uint width = uint(p.region.z);
    c = p.region.xy + ivec2(int(t % width), int(t / width));
    index = indexOf(level, c);
    return true;
}
