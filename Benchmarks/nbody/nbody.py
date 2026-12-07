# n-body (The Computer Language Benchmarks Game): models the orbits of the
# Jovian planets with a simple symplectic integrator. Floating-point heavy,
# array of small structs. Prints the system energy before and after.
import math
import sys


class Body:
    __slots__ = ("X", "Y", "Z", "VX", "VY", "VZ", "Mass")


def size_for(preset):
    if preset == "small":
        return 100000
    if preset == "large":
        return 10000000
    return 1000000


# Velocities are given in AU per day and masses in solar masses; the body
# stores AU per year and the solar-mass-scaled gravitational parameter.
def make_body(x, y, z, vx, vy, vz, mass):
    pi = 3.141592653589793
    solar_mass = 4.0 * pi * pi
    days_per_year = 365.24
    body = Body()
    body.X = x
    body.Y = y
    body.Z = z
    body.VX = vx * days_per_year
    body.VY = vy * days_per_year
    body.VZ = vz * days_per_year
    body.Mass = mass * solar_mass
    return body


def offset_momentum(bodies):
    pi = 3.141592653589793
    solar_mass = 4.0 * pi * pi
    px = 0.0
    py = 0.0
    pz = 0.0
    for i in range(len(bodies)):
        px += bodies[i].VX * bodies[i].Mass
        py += bodies[i].VY * bodies[i].Mass
        pz += bodies[i].VZ * bodies[i].Mass
    bodies[0].VX = -px / solar_mass
    bodies[0].VY = -py / solar_mass
    bodies[0].VZ = -pz / solar_mass


def energy(bodies):
    e = 0.0
    count = len(bodies)
    for i in range(count):
        vx = bodies[i].VX
        vy = bodies[i].VY
        vz = bodies[i].VZ
        e += 0.5 * bodies[i].Mass * (vx * vx + vy * vy + vz * vz)
        for j in range(i + 1, count):
            dx = bodies[i].X - bodies[j].X
            dy = bodies[i].Y - bodies[j].Y
            dz = bodies[i].Z - bodies[j].Z
            e -= bodies[i].Mass * bodies[j].Mass / math.sqrt(dx * dx + dy * dy + dz * dz)
    return e


def advance(bodies, dt):
    count = len(bodies)
    for i in range(count):
        for j in range(i + 1, count):
            dx = bodies[i].X - bodies[j].X
            dy = bodies[i].Y - bodies[j].Y
            dz = bodies[i].Z - bodies[j].Z
            distance_squared = dx * dx + dy * dy + dz * dz
            distance = math.sqrt(distance_squared)
            magnitude = dt / (distance_squared * distance)
            mass_i = bodies[i].Mass * magnitude
            mass_j = bodies[j].Mass * magnitude
            bodies[i].VX -= dx * mass_j
            bodies[i].VY -= dy * mass_j
            bodies[i].VZ -= dz * mass_j
            bodies[j].VX += dx * mass_i
            bodies[j].VY += dy * mass_i
            bodies[j].VZ += dz * mass_i
    for i in range(count):
        bodies[i].X += dt * bodies[i].VX
        bodies[i].Y += dt * bodies[i].VY
        bodies[i].Z += dt * bodies[i].VZ


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    steps = size_for(preset)

    bodies = []
    # Sun
    bodies.append(make_body(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0))
    # Jupiter
    bodies.append(make_body(4.84143144246472090e+00, -1.16032004402742839e+00, -1.03622044471123109e-01, 1.66007664274403694e-03, 7.69901118419740425e-03, -6.90460016972063023e-05, 9.54791938424326609e-04))
    # Saturn
    bodies.append(make_body(8.34336671824457987e+00, 4.12479856412430479e+00, -4.03523417114321381e-01, -2.76742510726862411e-03, 4.99852801234917238e-03, 2.30417297573763929e-05, 2.85885980666130812e-04))
    # Uranus
    bodies.append(make_body(1.28943695621391310e+01, -1.51111514016986312e+01, -2.23307578892655734e-01, 2.96460137564761618e-03, 2.37847173959480950e-03, -2.96589568540237556e-05, 4.36624404335156298e-05))
    # Neptune
    bodies.append(make_body(1.53796971148509165e+01, -2.59193146099879641e+01, 1.79258772950371181e-01, 2.68067772490389322e-03, 1.62824170038242295e-03, -9.51592254519715870e-05, 5.15138902046611451e-05))

    offset_momentum(bodies)
    print("%g" % energy(bodies))
    dt = 0.01
    for step in range(steps):
        advance(bodies, dt)
    print("%g" % energy(bodies))


main(sys.argv[1:])
