#version 450
vec3 corners[3] = vec3[](vec3(-.8,-.8,.2), vec3(.8,-.8,.6), vec3(0,.8,.4));
void main() {
    vec3 p = corners[gl_VertexIndex];
    gl_Position = vec4(p, 1.0 + p.z * .25);
}
