#version 450
layout(location=0) in vec2 uv;
layout(location=0) out vec4 color;

float hash(vec2 p) {
    vec3 h = fract(vec3(p.xyx) * vec3(.107, .113, .103));
    h += dot(h, h.yzx + 19.19);
    return fract((h.x + h.y) * h.z);
}
float noise(float x) {
    float n = floor(x);
    return mix(hash(vec2(n, 4)), hash(vec2(n + 1, 4)), smoothstep(0., 1., x - n));
}
void main() {
    float x = uv.x, y = uv.y;
    vec3 sky = mix(vec3(.031,.047,.155), vec3(.21,.33,.53), smoothstep(.0,.84,y));
    float light = exp(-4.5 * length((uv - vec2(.72,.69)) * vec2(1.55,1.9)));
    sky += vec3(.75,.29,.12) * light;
    vec2 star = uv * vec2(384.,216.);
    sky += smoothstep(.98,1.,hash(floor(star))) * (1. - smoothstep(.0,.24,length(fract(star)-.5)))
           * .56 * (1. - smoothstep(.12,.67,y));
    for (int i=0; i<3; ++i) {
        float f = float(i);
        float edge = .34 + .12*sin(x*6. + f*.45) - .15*x + .04*sin(x*13. + f*.5) + .055*f;
        float dy = edge - y;
        float ribbon = exp(-abs(dy) * (dy < 0. ? 51. : 10.)) * (.4 + .6 * noise(8.*x + f));
        ribbon *= .8 + .18 * noise(230.*x + y*12.) + .09 * noise(70.*x + y);
        sky += mix(vec3(.05,.66,.49),vec3(.27,.12,.68),smoothstep(.0,.22,dy)+.05*f)
               * ribbon * (.48 + .32*sin(x*7.+.1*f));
    }
    for (int i=0; i<4; ++i) {
        float f = float(i);
        float a = x + f*2.3;
        float ridge = .66 + f*.084 + .07*sin(a*5.) - .09*noise(9.*a) - .026*noise(35.*a)
                      - .009*noise(120.*a) - .002*noise(540.*a);
        vec3 hill = mix(vec3(.18,.22,.43),vec3(.022,.036,.094),f/3.);
        hill += light * vec3(.35,.17,.13) * (1.-f/3.);
        sky = mix(sky, hill, smoothstep(ridge-.0008,ridge+.0008,y));
    }
    sky += (hash(gl_FragCoord.xy)-.5)/255.;
    color = vec4(sky.bgr, 1.0); // Aurora uses little-endian XRGB8888.
}
