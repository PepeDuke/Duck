// n-body (The Computer Language Benchmarks Game): models the orbits of the
// Jovian planets with a simple symplectic integrator. Floating-point heavy,
// array of small structs. Prints the system energy before and after.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

struct Body
{
    double X;
    double Y;
    double Z;
    double VX;
    double VY;
    double VZ;
    double Mass;
};

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 100000;
    if (preset == "large")
        return 10000000;
    return 1000000;
}

// Velocities are given in AU per day and masses in solar masses; the body
// stores AU per year and the solar-mass-scaled gravitational parameter.
static Body MakeBody(double x, double y, double z, double vx, double vy, double vz, double mass)
{
    double pi = 3.141592653589793;
    double solarMass = 4.0 * pi * pi;
    double daysPerYear = 365.24;
    Body body;
    body.X = x;
    body.Y = y;
    body.Z = z;
    body.VX = vx * daysPerYear;
    body.VY = vy * daysPerYear;
    body.VZ = vz * daysPerYear;
    body.Mass = mass * solarMass;
    return body;
}

static void OffsetMomentum(std::vector<Body>& bodies)
{
    double pi = 3.141592653589793;
    double solarMass = 4.0 * pi * pi;
    double px = 0.0;
    double py = 0.0;
    double pz = 0.0;
    for (long long i = 0; i < (long long)bodies.size(); i++)
    {
        px += bodies[i].VX * bodies[i].Mass;
        py += bodies[i].VY * bodies[i].Mass;
        pz += bodies[i].VZ * bodies[i].Mass;
    }
    bodies[0].VX = -px / solarMass;
    bodies[0].VY = -py / solarMass;
    bodies[0].VZ = -pz / solarMass;
}

static double Energy(std::vector<Body>& bodies)
{
    double e = 0.0;
    long long count = (long long)bodies.size();
    for (long long i = 0; i < count; i++)
    {
        double vx = bodies[i].VX;
        double vy = bodies[i].VY;
        double vz = bodies[i].VZ;
        e += 0.5 * bodies[i].Mass * (vx * vx + vy * vy + vz * vz);
        for (long long j = i + 1; j < count; j++)
        {
            double dx = bodies[i].X - bodies[j].X;
            double dy = bodies[i].Y - bodies[j].Y;
            double dz = bodies[i].Z - bodies[j].Z;
            e -= bodies[i].Mass * bodies[j].Mass / std::sqrt(dx * dx + dy * dy + dz * dz);
        }
    }
    return e;
}

static void Advance(std::vector<Body>& bodies, double dt)
{
    long long count = (long long)bodies.size();
    for (long long i = 0; i < count; i++)
    {
        for (long long j = i + 1; j < count; j++)
        {
            double dx = bodies[i].X - bodies[j].X;
            double dy = bodies[i].Y - bodies[j].Y;
            double dz = bodies[i].Z - bodies[j].Z;
            double distanceSquared = dx * dx + dy * dy + dz * dz;
            double distance = std::sqrt(distanceSquared);
            double magnitude = dt / (distanceSquared * distance);
            double massI = bodies[i].Mass * magnitude;
            double massJ = bodies[j].Mass * magnitude;
            bodies[i].VX -= dx * massJ;
            bodies[i].VY -= dy * massJ;
            bodies[i].VZ -= dz * massJ;
            bodies[j].VX += dx * massI;
            bodies[j].VY += dy * massI;
            bodies[j].VZ += dz * massI;
        }
    }
    for (long long i = 0; i < count; i++)
    {
        bodies[i].X += dt * bodies[i].VX;
        bodies[i].Y += dt * bodies[i].VY;
        bodies[i].Z += dt * bodies[i].VZ;
    }
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int steps = SizeFor(preset);

    std::vector<Body> bodies;
    // Sun
    bodies.push_back(MakeBody(0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1.0));
    // Jupiter
    bodies.push_back(MakeBody(4.84143144246472090e+00, -1.16032004402742839e+00, -1.03622044471123109e-01, 1.66007664274403694e-03, 7.69901118419740425e-03, -6.90460016972063023e-05, 9.54791938424326609e-04));
    // Saturn
    bodies.push_back(MakeBody(8.34336671824457987e+00, 4.12479856412430479e+00, -4.03523417114321381e-01, -2.76742510726862411e-03, 4.99852801234917238e-03, 2.30417297573763929e-05, 2.85885980666130812e-04));
    // Uranus
    bodies.push_back(MakeBody(1.28943695621391310e+01, -1.51111514016986312e+01, -2.23307578892655734e-01, 2.96460137564761618e-03, 2.37847173959480950e-03, -2.96589568540237556e-05, 4.36624404335156298e-05));
    // Neptune
    bodies.push_back(MakeBody(1.53796971148509165e+01, -2.59193146099879641e+01, 1.79258772950371181e-01, 2.68067772490389322e-03, 1.62824170038242295e-03, -9.51592254519715870e-05, 5.15138902046611451e-05));

    OffsetMomentum(bodies);
    std::printf("%g\n", Energy(bodies));
    double dt = 0.01;
    for (int step = 0; step < steps; step++)
        Advance(bodies, dt);
    std::printf("%g\n", Energy(bodies));
    return 0;
}
