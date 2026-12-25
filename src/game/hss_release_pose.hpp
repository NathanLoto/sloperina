#pragma once

#include <algorithm>
#include <array>
#include "core/math.hpp"

namespace gz::game {

// Empirical residual of the prior two-bone release estimate. 259 forced
// setups from earlier logs; log2(2).txt (29 setups) held out from fit.
// Local features: sin/cos pitch, idle left side/forward/up, idle right
// forward/side/up. No world coordinates, material or collision data.
// See tools/fit_hss_release_pose.py for coefficients and validation.
inline Vec3 hss_release_pose_refinement(const std::array<f32,8>& x) noexcept {
  constexpr std::array<f32,8> lower={-9.3969302064e-01f, 3.4201904475e-01f, -5.1688879667e-01f, 9.3506396627e-04f, 3.4570000000e-01f, 3.2067326610e-02f, 2.8543904253e-01f, 5.2609700000e-01f};
  constexpr std::array<f32,8> upper={9.3533642516e-01f, 9.9999999676e-01f, 1.5101900311e-03f, 6.1053990212e-01f, 1.5312460000e+00f, 3.7179074367e-01f, 4.0209791403e-01f, 1.0049680000e+00f};
  constexpr std::array<Vec3,45> coefficients={{
    {8.1064112534e-02f, -1.5421149679e-02f, 8.0092713676e-02f},
    {-5.3030972467e-03f, -2.5331848249e-03f, -1.0901427115e-02f},
    {5.0418001768e-03f, -1.4804846628e-04f, -2.5555709760e-02f},
    {8.1577292891e-02f, 8.4417684854e-02f, 4.1429908858e-01f},
    {9.8628099764e-03f, 1.0017827390e-02f, 9.3816314035e-03f},
    {-1.3879871594e-02f, -7.6136441582e-03f, -1.0475089374e-02f},
    {-5.3845430158e-02f, 4.6380548209e-02f, -6.5347550439e-03f},
    {-3.3049133250e-01f, 1.3962029787e-01f, 1.6720566280e-01f},
    {1.7876009540e-03f, -3.2034940588e-03f, -4.5195740821e-03f},
    {-1.7513065838e-03f, 3.1060625285e-03f, 3.3344286761e-03f},
    {2.7159631760e-02f, 9.7304443143e-03f, 8.3367201628e-03f},
    {2.1759057321e-01f, -4.8270215747e-02f, -3.5166585326e-01f},
    {5.0642201586e-02f, 1.1299819216e-02f, 6.8684422364e-02f},
    {-3.3400632245e-03f, -5.5177527811e-04f, -1.7958428793e-02f},
    {-3.4798571582e-02f, -4.7631988048e-03f, -1.5108880548e-01f},
    {-1.0076304683e-02f, 5.9718784733e-03f, -1.3880270986e-02f},
    {-3.5775014700e-03f, 1.9621491120e-03f, -1.2250291084e-03f},
    {1.7513065837e-03f, -3.1060625285e-03f, -3.3344286761e-03f},
    {1.0352522275e-01f, -1.1344821072e-01f, -7.4746104591e-02f},
    {-4.0496779272e-02f, -2.0646920264e-04f, -3.7028726244e-02f},
    {4.0391738326e-03f, -1.2116271229e-03f, -2.0805844269e-02f},
    {1.3519241313e-03f, -2.0910846869e-02f, -1.4001100057e-01f},
    {1.6686062660e-02f, -1.4102703829e-02f, 6.5432004600e-02f},
    {1.4138383104e-02f, -3.2393750859e-03f, -8.1782902984e-02f},
    {-7.5890175809e-01f, 3.2865004650e-01f, 1.3161258183e+00f},
    {3.4242015594e-01f, -3.3126394865e-01f, -2.8168280506e-01f},
    {-6.9450210687e-02f, 1.3757370175e-01f, -1.0424199367e-01f},
    {-2.3306369535e+00f, 4.8278533806e-02f, -1.4770594991e-01f},
    {8.6955042164e-02f, 1.0063127704e-01f, 1.0691523592e+00f},
    {-4.4812446396e-04f, 1.1575517057e-01f, -2.7378711391e-01f},
    {-8.6333785044e-02f, 9.9829578478e-03f, -1.5557256811e-01f},
    {3.3762400319e-02f, 2.0971621250e-03f, 9.8461530340e-02f},
    {1.5857794239e-01f, -1.2729111610e-03f, 1.8493898768e-01f},
    {-5.9988827433e-03f, -1.1178537520e-02f, 2.4552985187e-02f},
    {2.6715656168e-02f, -9.6212270560e-03f, 2.1520399705e-02f},
    {-5.3816538627e-03f, -3.6060118320e-03f, -7.4020718363e-03f},
    {-8.5842709357e-02f, -1.0635917274e-02f, 5.8232781922e-03f},
    {-6.3476230851e-02f, 7.1358310262e-03f, -4.3862179598e-02f},
    {-2.9682983970e-04f, -1.7003390298e-03f, 1.1132466157e-02f},
    {-4.5697118578e-01f, -2.9912639942e-01f, -8.1790095626e-01f},
    {-1.6967587089e-01f, 1.8858180224e-01f, 1.7348116206e-01f},
    {3.0820751131e-02f, 4.0879421727e-02f, 3.2993013898e-01f},
    {8.3551061810e-01f, -3.4892930639e-01f, -1.5698795476e-01f},
    {-5.2461829340e-02f, 8.0001375785e-02f, -2.2277015612e-01f},
    {1.7751669242e-02f, 7.0881861140e-03f, 5.4127345240e-02f},
  }};
  // Full contribution within the observed pose range; taper smoothly
  // over 0.05 local units and revert outside it. Reject non-finite input.
  f32 overshoot=0;
  for (usize i=0; i<x.size(); ++i) {
    if (!is_bounded(x[i],3.0f)) return {};
    overshoot=std::max(overshoot,std::max(lower[i]-x[i],x[i]-upper[i]));
  }
  const f32 blend=std::clamp(1.0f-overshoot/0.05f,0.0f,1.0f);
  if (blend==0) return {};
  Vec3 correction=coefficients[0];
  for (usize i=0; i<x.size(); ++i) correction+=coefficients[i+1]*x[i];
  usize k=9;
  for (usize i=0; i<x.size(); ++i)
    for (usize j=i; j<x.size(); ++j)
      correction+=coefficients[k++]*(x[i]*x[j]);
  const f32 length=correction.length();
  // Independent of collision class: at most 7 cm extra correction.
  if (!correction.bounded(1.0f)) return {};
  if (length>0.07f) correction*=0.07f/length;
  return correction*blend;
}

} // namespace gz::game
