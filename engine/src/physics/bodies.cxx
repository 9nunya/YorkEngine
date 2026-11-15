#include "engine/physics/bodies.hxx"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <type_traits>

#include <glm/gtc/constants.hpp>

namespace york::engine::physics {
    namespace {
        bool finite(float value) {
            return std::isfinite(value);
        }

        bool finite(glm::vec3 value) {
            return finite(value.x) && finite(value.y) && finite(value.z);
        }

        bool validFrame(const PFrame &frame) {
            const glm::quat &rotation = frame.rotation;
            return finite(frame.position) && finite(rotation.w) && finite(rotation.x) &&
                   finite(rotation.y) && finite(rotation.z) && glm::dot(rotation, rotation) > 1e-12f;
        }

        bool fullDimensional(const std::vector<glm::vec3> &points) {
            if (points.size() < 4)
                return false;
            const glm::vec3 origin = points[0];
            for (std::size_t first = 1; first < points.size(); ++first)
                for (std::size_t second = first + 1; second < points.size(); ++second)
                    for (std::size_t third = second + 1; third < points.size(); ++third)
                        if (std::abs(glm::dot(glm::cross(points[first] - origin, points[second] - origin),
                                              points[third] - origin)) > 1e-8f)
                            return true;
            return false;
        }

        struct ShapeMass {
            float mass;
            glm::mat3 inertia;
            glm::vec3 center;
        };

        glm::vec3 boxInertiaPerMass(glm::vec3 size) {
            return {(size.y * size.y + size.z * size.z) / 12.0f,
                    (size.x * size.x + size.z * size.z) / 12.0f,
                    (size.x * size.x + size.y * size.y) / 12.0f};
        }

        ShapeMass shapeMass(const Collider &collider) {
            return std::visit([&](const auto &shape) -> ShapeMass {
                using Shape = std::decay_t<decltype(shape)>;
                float volume{};
                glm::vec3 inertiaPerMass{};
                glm::vec3 localCenter{};
                if constexpr (std::is_same_v<Shape, Shapes::Sphere>) {
                    volume = 4.0f / 3.0f * glm::pi<float>() * shape.radius * shape.radius * shape.radius;
                    inertiaPerMass = glm::vec3{0.4f * shape.radius * shape.radius};
                } else if constexpr (std::is_same_v<Shape, Shapes::Box>) {
                    const glm::vec3 size{shape.length, shape.height, shape.width};
                    volume = size.x * size.y * size.z;
                    inertiaPerMass = boxInertiaPerMass(size);
                } else if constexpr (std::is_same_v<Shape, Shapes::Capsule>) {
                    const float radius = shape.radius;
                    const float height = shape.height;
                    const float cylinderVolume = glm::pi<float>() * radius * radius * height;
                    const float sphereVolume = 4.0f / 3.0f * glm::pi<float>() * radius * radius * radius;
                    volume = cylinderVolume + sphereVolume;
                    const float axial = (cylinderVolume * 0.5f * radius * radius +
                                         sphereVolume * 0.4f * radius * radius) / volume;
                    const float transverse = (cylinderVolume * (3.0f * radius * radius + height * height) / 12.0f +
                        sphereVolume * (0.4f * radius * radius + 0.375f * height * radius +
                                        0.25f * height * height)) / volume;
                    inertiaPerMass = {transverse, axial, transverse};
                } else {
                    // Approximate hull mass and inertia with its local bounding box.
                    glm::vec3 minimum = shape.points.front();
                    glm::vec3 maximum = minimum;
                    for (const glm::vec3 point : shape.points) {
                        minimum = glm::min(minimum, point);
                        maximum = glm::max(maximum, point);
                    }
                    localCenter = (minimum + maximum) * 0.5f;
                    const glm::vec3 size = maximum - minimum;
                    volume = size.x * size.y * size.z;
                    inertiaPerMass = boxInertiaPerMass(size);
                }

                const float mass = volume * collider.density;
                glm::mat3 inertia{0.0f};
                inertia[0][0] = inertiaPerMass.x * mass;
                inertia[1][1] = inertiaPerMass.y * mass;
                inertia[2][2] = inertiaPerMass.z * mass;
                const glm::mat3 rotation = glm::mat3_cast(glm::normalize(collider.localPose.rotation));
                return {mass, rotation * inertia * glm::transpose(rotation),
                        collider.localPose.transformPoint(localCenter)};
            }, collider.geometry);
        }
    }

    void validate(const Collider &collider) {
        if (!validFrame(collider.localPose) || !finite(collider.density) || collider.density <= 0.0f ||
            !finite(collider.material.friction) || collider.material.friction < 0.0f ||
            !finite(collider.material.restitution) || collider.material.restitution < 0.0f ||
            collider.material.restitution > 1.0f)
            throw std::invalid_argument("invalid collider pose, density, or material");

        const bool valid = std::visit([](const auto &shape) {
            using Shape = std::decay_t<decltype(shape)>;
            if constexpr (std::is_same_v<Shape, Shapes::Sphere>) {
                return finite(shape.radius) && shape.radius > 0.0f;
            } else if constexpr (std::is_same_v<Shape, Shapes::Box>) {
                return finite(shape.length) && finite(shape.width) && finite(shape.height) &&
                       shape.length > 0.0f && shape.width > 0.0f && shape.height > 0.0f;
            } else if constexpr (std::is_same_v<Shape, Shapes::Capsule>) {
                return finite(shape.radius) && finite(shape.height) && shape.radius > 0.0f && shape.height >= 0.0f;
            } else {
                return std::all_of(shape.points.begin(), shape.points.end(),
                                   [](glm::vec3 point) { return finite(point); }) && fullDimensional(shape.points);
            }
        }, collider.geometry);
        if (!valid)
            throw std::invalid_argument("invalid collision geometry");
    }

    void validate(const BodyDescription &description) {
        if ((description.mode != BodyMode::Static && description.mode != BodyMode::Kinematic &&
             description.mode != BodyMode::Dynamic) ||
            !finite(description.mass) || description.mass < 0.0f ||
            !finite(description.linearDamping) || description.linearDamping < 0.0f ||
            !finite(description.angularDamping) || description.angularDamping < 0.0f ||
            (description.mode == BodyMode::Dynamic && description.colliders.empty()))
            throw std::invalid_argument("invalid body description");
        for (const Collider &collider : description.colliders)
            validate(collider);
        if (description.continuousCollision &&
            (description.colliders.size() != 1 ||
             !std::holds_alternative<Shapes::Sphere>(description.colliders.front().geometry) ||
             glm::dot(description.colliders.front().localPose.position,
                      description.colliders.front().localPose.position) > 1e-12f))
            throw std::invalid_argument("continuous collision requires a single centered sphere");
    }

    RigidBody makeRigidBody(const BodyDescription &description, PFrame pose) {
        validate(description);
        if (!validFrame(pose))
            throw std::invalid_argument("invalid body pose");
        pose.rotation = glm::normalize(pose.rotation);

        RigidBody body;
        body.mode = description.mode;
        body.worldPose = pose;
        body.colliders = description.colliders;
        body.linearDamping = description.linearDamping;
        body.angularDamping = description.angularDamping;
        body.continuousCollision = description.continuousCollision;
        if (description.mode != BodyMode::Dynamic) {
            body.massProperties.mass = 0.0f;
            return body;
        }

        std::vector<ShapeMass> shapes;
        float totalMass = 0.0f;
        glm::vec3 center{0.0f};
        for (const Collider &collider : description.colliders) {
            shapes.push_back(shapeMass(collider));
            totalMass += shapes.back().mass;
            center += shapes.back().mass * shapes.back().center;
        }
        if (!finite(totalMass) || totalMass <= 0.0f)
            throw std::invalid_argument("body mass is not finite and positive");
        center /= totalMass;

        // Shift each collider's inertia to the compound center of mass.
        glm::mat3 inertia{0.0f};
        for (const ShapeMass &shape : shapes) {
            const glm::vec3 offset = shape.center - center;
            inertia += shape.inertia + shape.mass *
                (glm::dot(offset, offset) * glm::mat3{1.0f} - glm::outerProduct(offset, offset));
        }
        const float mass = description.mass > 0.0f ? description.mass : totalMass;
        inertia *= mass / totalMass;
        const float determinant = glm::determinant(inertia);
        if (!finite(mass) || !finite(determinant) || determinant <= 0.0f)
            throw std::invalid_argument("body inertia is invalid");
        body.massProperties = {mass, center};
        body.inverseMass = 1.0f / mass;
        body.inverseInertiaLocal = glm::inverse(inertia);
        return body;
    }
}
