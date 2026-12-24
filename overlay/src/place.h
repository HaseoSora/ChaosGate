#pragma once

// Where a map part stands in the world. The client only hands over the matrix from a part to the screen; taking the
// projection and the camera off it leaves the part's place.
namespace cg::place {

// The client built a camera. view is 16 floats, row vectors.
void Camera(const float* view);

// A model's place, with the light block built for it, and later the matrix that drew the model with that block. Together
// they show which of the last cameras is in use, and whether the sums are right at all.
void Model(const void* block, const float* world);
void Check(const void* block, const float* clip);

// The part's three axes and its position, in the world and as the camera sees them, and the camera itself: 12 floats each.
struct Spot {
    float world[12], seen[12], camera[12];
};
// False while the camera is not proven.
bool Find(const float* clip, Spot& spot);

// Screen coordinates, 4 floats, back to where the camera sees the point; distances there are those of the world.
void Unproject(const float* screen, float* seen);

constexpr int kFromModels = 100;
struct State {
    int age;       // how many cameras back, kFromModels for one worked out from the models, -1 not proven
    float agreed;  // share of the models that agreed in the last window
    float off;     // how far the nearest built camera was from the models' own
};
State Now();

} // namespace cg::place
