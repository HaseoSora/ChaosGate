#pragma once

// Where a map part stands in the world. The client only hands over the matrix from a part to the screen; taking the
// projection and the camera off it leaves the part's place.
namespace cg::place {

// The camera the next picture is drawn with. view is 16 floats, row vectors.
void Camera(const float* view);

// A model's place, with the light block built for it, and later the matrix that drew the model with that block. Together
// they give a camera where the client hands over none, as when choosing a character.
void Model(const void* block, const float* world);
void Check(const void* block, const float* clip);

// The part's three axes and its position, in the world and as the camera sees them, and the camera itself: 12 floats each.
struct Spot {
    float world[12], seen[12], camera[12];
};
// False while the camera is not known.
bool Find(const float* clip, Spot& spot);

// The client's fixed projection at 0x143D3DC18: 45 degrees, view depth in w. It is centred on 2048, and every draw then
// takes 1792 and 1824 off, so the middle of the 512x448 picture is at 256 and 224.
constexpr float kX = 618.0386719f, kY = 721.0451050f, kMiddleX = 2048.0f - 1792.0f, kMiddleY = 2048.0f - 1824.0f;

// Screen coordinates, 4 floats, back to where the camera sees the point; distances there are those of the world.
template <typename Float>
void Unproject(const Float* screen, Float* seen)
{
    seen[0] = (screen[0] - kMiddleX * screen[3]) * (1.0f / kX);
    seen[1] = (screen[1] - kMiddleY * screen[3]) * (1.0f / kY);
    seen[2] = screen[3];
}

constexpr int kFromModels = 100;
struct State {
    int age;       // 0 for the client's own camera, kFromModels for one worked out from the models, -1 not known
    float agreed;  // share of the models that agreed in the last window
    float off;     // how far the nearest built camera was from the models' own
};
State Now();

} // namespace cg::place
