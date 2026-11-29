// Weather (wrain1, run/app/weather.cpp, docs/weather.md): the puddles and the rain's rings on them, shared by the
// reflection G-buffer (fs_rm_ssrmask.sc: a puddle's strength, smoothness and rippled normal), the wet look
// (fs_rm_wet.sc: its darkening) and the rain (fs_rm_rain.sc: its splashes), so a puddle is the same place in all three.
// Everything is keyed to world position (x, z), so puddles stay put as the camera moves.

// a hash of a 2D cell (no sin: steady across GPUs)
float wxHash(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float wxNoise(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(mix(wxHash(i), wxHash(i + vec2(1.0, 0.0)), u.x),
               mix(wxHash(i + vec2(0.0, 1.0)), wxHash(i + vec2(1.0, 1.0)), u.x), u.y);
}

// the puddle field (0 .. 1, a smooth noise of a few units' scale, wider blobs with small ones on their edges)
float wxField(vec2 xz)
{
    return wxNoise(xz * 0.19) * 0.62 + wxNoise(xz * 0.61 + vec2(17.3, 5.1)) * 0.38;
}

// standing water at world (x, z): 0 none .. 1 a puddle. amount (0 .. 1) spreads them from the field's highest points
float wxPuddle(vec2 xz, float amount)
{
    if (amount <= 0.001)
        return 0.0;
    float th = mix(0.80, 0.50, amount);
    return smoothstep(th, th + 0.04, wxField(xz));
}

// the damp rim around a puddle (0 .. 1): the ground darker where the water has just been or is about to be
float wxDamp(vec2 xz, float amount)
{
    float th = mix(0.80, 0.50, amount) - 0.10;
    return smoothstep(th, th + 0.10, wxField(xz));
}

// the rain's rings on standing water: the slope (dh/dx, dh/dz) at world (x, z), time t (seconds), rain (0 .. 1: how
// many cells have a drop). Cells of 0.4 units, one drop each per 0.8 s at a hashed place and phase; the four cells
// around the point
vec2 wxRipple(vec2 xz, float t, float rain)
{
    vec2 g = xz / 0.4;
    vec2 base = floor(g - 0.5);
    vec2 s = vec2(0.0, 0.0);
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            vec2 cell = base + vec2(float(i), float(j));
            float h = wxHash(cell);
            if (wxHash(cell + vec2(71.3, 19.7)) > rain)
                continue;
            float age = fract(t * 1.25 + h);
            vec2 ctr = cell + 0.2 + 0.6 * vec2(h, wxHash(cell + vec2(13.7, 41.1)));
            vec2 d = g - ctr;
            float r = length(d);
            float x = (r - age * 0.9) * 12.0;
            float wave = sin(x) * exp(-x * x * 0.12) * (1.0 - age) * (1.0 - age);
            s += (r > 1e-4 ? d / r : vec2(0.0, 0.0)) * wave * 0.45;
        }
    }
    return s;
}

// a drop's splash on the ground at world (x, z): 0 .. 1 brightness (a small crown expanding fast, then gone). Cells
// of 0.55 units, a drop each per 0.6 s where the rain has one
float wxSplash(vec2 xz, float t, float rain)
{
    vec2 g = xz / 0.55;
    vec2 base = floor(g - 0.5);
    float v = 0.0;
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            vec2 cell = base + vec2(float(i), float(j));
            float h = wxHash(cell + vec2(3.1, 7.7));
            if (wxHash(cell + vec2(29.9, 11.3)) > rain)
                continue;
            float age = fract(t * 1.6 + h);
            if (age > 0.25)
                continue;
            float a = age / 0.25;
            vec2 ctr = cell + 0.15 + 0.7 * vec2(h, wxHash(cell + vec2(5.3, 61.7)));
            float r = length(g - ctr) * 0.55;                 // (world units)
            float rr = 0.015 + 0.09 * a;
            float ring = 1.0 - smoothstep(0.0, 0.018, abs(r - rr));
            float dot0 = (1.0 - smoothstep(0.0, 0.025, r)) * (1.0 - a);
            v += (ring * 0.7 + dot0) * (1.0 - a);
        }
    }
    return v;
}
