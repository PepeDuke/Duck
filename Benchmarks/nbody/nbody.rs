// n-body (The Computer Language Benchmarks Game): models the orbits of the
// Jovian planets with a simple symplectic integrator. Floating-point heavy,
// array of small structs. Prints the system energy before and after.
#[derive(Clone, Copy)]
struct Body {
    x: f64,
    y: f64,
    z: f64,
    vx: f64,
    vy: f64,
    vz: f64,
    mass: f64,
}

fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 100000;
    }
    if preset == "large" {
        return 10000000;
    }
    1000000
}

// Velocities are given in AU per day and masses in solar masses; the body
// stores AU per year and the solar-mass-scaled gravitational parameter.
fn make_body(x: f64, y: f64, z: f64, vx: f64, vy: f64, vz: f64, mass: f64) -> Body {
    let pi = 3.141592653589793;
    let solar_mass = 4.0 * pi * pi;
    let days_per_year = 365.24;
    Body {
        x: x,
        y: y,
        z: z,
        vx: vx * days_per_year,
        vy: vy * days_per_year,
        vz: vz * days_per_year,
        mass: mass * solar_mass,
    }
}

fn offset_momentum(bodies: &mut Vec<Body>) {
    let pi = 3.141592653589793;
    let solar_mass = 4.0 * pi * pi;
    let mut px = 0.0;
    let mut py = 0.0;
    let mut pz = 0.0;
    for i in 0..bodies.len() {
        px += bodies[i].vx * bodies[i].mass;
        py += bodies[i].vy * bodies[i].mass;
        pz += bodies[i].vz * bodies[i].mass;
    }
    bodies[0].vx = -px / solar_mass;
    bodies[0].vy = -py / solar_mass;
    bodies[0].vz = -pz / solar_mass;
}

fn energy(bodies: &Vec<Body>) -> f64 {
    let mut e = 0.0;
    let count = bodies.len();
    for i in 0..count {
        let vx = bodies[i].vx;
        let vy = bodies[i].vy;
        let vz = bodies[i].vz;
        e += 0.5 * bodies[i].mass * (vx * vx + vy * vy + vz * vz);
        for j in i + 1..count {
            let dx = bodies[i].x - bodies[j].x;
            let dy = bodies[i].y - bodies[j].y;
            let dz = bodies[i].z - bodies[j].z;
            e -= bodies[i].mass * bodies[j].mass / (dx * dx + dy * dy + dz * dz).sqrt();
        }
    }
    e
}

fn advance(bodies: &mut Vec<Body>, dt: f64) {
    let count = bodies.len();
    for i in 0..count {
        for j in i + 1..count {
            let dx = bodies[i].x - bodies[j].x;
            let dy = bodies[i].y - bodies[j].y;
            let dz = bodies[i].z - bodies[j].z;
            let distance_squared = dx * dx + dy * dy + dz * dz;
            let distance = distance_squared.sqrt();
            let magnitude = dt / (distance_squared * distance);
            let mass_i = bodies[i].mass * magnitude;
            let mass_j = bodies[j].mass * magnitude;
            bodies[i].vx -= dx * mass_j;
            bodies[i].vy -= dy * mass_j;
            bodies[i].vz -= dz * mass_j;
            bodies[j].vx += dx * mass_i;
            bodies[j].vy += dy * mass_i;
            bodies[j].vz += dz * mass_i;
        }
    }
    for i in 0..count {
        bodies[i].x += dt * bodies[i].vx;
        bodies[i].y += dt * bodies[i].vy;
        bodies[i].z += dt * bodies[i].vz;
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let steps = size_for(&preset);

    let mut bodies: Vec<Body> = Vec::new();
    // Sun
    bodies.push(make_body(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0));
    // Jupiter
    bodies.push(make_body(4.84143144246472090e+00, -1.16032004402742839e+00, -1.03622044471123109e-01, 1.66007664274403694e-03, 7.69901118419740425e-03, -6.90460016972063023e-05, 9.54791938424326609e-04));
    // Saturn
    bodies.push(make_body(8.34336671824457987e+00, 4.12479856412430479e+00, -4.03523417114321381e-01, -2.76742510726862411e-03, 4.99852801234917238e-03, 2.30417297573763929e-05, 2.85885980666130812e-04));
    // Uranus
    bodies.push(make_body(1.28943695621391310e+01, -1.51111514016986312e+01, -2.23307578892655734e-01, 2.96460137564761618e-03, 2.37847173959480950e-03, -2.96589568540237556e-05, 4.36624404335156298e-05));
    // Neptune
    bodies.push(make_body(1.53796971148509165e+01, -2.59193146099879641e+01, 1.79258772950371181e-01, 2.68067772490389322e-03, 1.62824170038242295e-03, -9.51592254519715870e-05, 5.15138902046611451e-05));

    offset_momentum(&mut bodies);
    println!("{}", format_g(energy(&bodies)));
    let dt = 0.01;
    for _step in 0..steps {
        advance(&mut bodies, dt);
    }
    println!("{}", format_g(energy(&bodies)));
}

// Formats a double like C's printf("%g"): six significant digits, trailing
// zeros removed, scientific notation outside 1e-4 <= |x| < 1e6.
fn format_g(x: f64) -> String {
    if x == 0.0 {
        return "0".to_string();
    }
    let scientific = format!("{:.5e}", x);
    let (mantissa, exponent) = scientific.split_once('e').unwrap();
    let exponent: i32 = exponent.parse().unwrap();
    if exponent < -4 || exponent >= 6 {
        let mantissa = trim_zeros(mantissa);
        let sign = if exponent < 0 { '-' } else { '+' };
        format!("{}e{}{:02}", mantissa, sign, exponent.abs())
    } else {
        trim_zeros(&format!("{:.*}", (5 - exponent) as usize, x))
    }
}

fn trim_zeros(text: &str) -> String {
    if text.contains('.') {
        text.trim_end_matches('0').trim_end_matches('.').to_string()
    } else {
        text.to_string()
    }
}
