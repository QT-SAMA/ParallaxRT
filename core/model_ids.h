#pragma once
namespace parallaxrt {
inline constexpr int kDefaultDepthModel=14;
inline constexpr bool isDepthModel(int id) noexcept{return id>=14&&id<=17;}
inline constexpr int migrateDepthModel(int id) noexcept{return id==18?15:isDepthModel(id)?id:kDefaultDepthModel;}
}
