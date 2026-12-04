/**
 * @file scan_adaptive_smoke.cpp
 * @brief 自动扫描容量自适应验证
 *
 * 扫描按实际 bean 数量物化（两遍：去重计数 → 按数定容），无人为上限。
 * 本 TU 全局命名空间定义 130 个 [[=Bean{}]]（原定长容量 128 之上），
 * 断言扫描结果精确 == 130——超旧上限的 bean 集合正常被发现。
 *
 * 附：0 个 bean 的应用（空 TU 扫描 N=0）由既有用例覆盖（cache_smoke 的
 * CacheApp 无组件 bean，N=0 路径经零长度 array 守卫通过）。
 */
import cboot.app;
import std;                    // 扫描模板体在消费方实例化，std::vector
                               //（members_of 返回）名字须可见——消费方约定

#define BEAN(n) struct [[=Bean{}]] AdaptiveBean##n {};
BEAN(0)   BEAN(1)   BEAN(2)   BEAN(3)   BEAN(4)
BEAN(5)   BEAN(6)   BEAN(7)   BEAN(8)   BEAN(9)
BEAN(10)  BEAN(11)  BEAN(12)  BEAN(13)  BEAN(14)
BEAN(15)  BEAN(16)  BEAN(17)  BEAN(18)  BEAN(19)
BEAN(20)  BEAN(21)  BEAN(22)  BEAN(23)  BEAN(24)
BEAN(25)  BEAN(26)  BEAN(27)  BEAN(28)  BEAN(29)
BEAN(30)  BEAN(31)  BEAN(32)  BEAN(33)  BEAN(34)
BEAN(35)  BEAN(36)  BEAN(37)  BEAN(38)  BEAN(39)
BEAN(40)  BEAN(41)  BEAN(42)  BEAN(43)  BEAN(44)
BEAN(45)  BEAN(46)  BEAN(47)  BEAN(48)  BEAN(49)
BEAN(50)  BEAN(51)  BEAN(52)  BEAN(53)  BEAN(54)
BEAN(55)  BEAN(56)  BEAN(57)  BEAN(58)  BEAN(59)
BEAN(60)  BEAN(61)  BEAN(62)  BEAN(63)  BEAN(64)
BEAN(65)  BEAN(66)  BEAN(67)  BEAN(68)  BEAN(69)
BEAN(70)  BEAN(71)  BEAN(72)  BEAN(73)  BEAN(74)
BEAN(75)  BEAN(76)  BEAN(77)  BEAN(78)  BEAN(79)
BEAN(80)  BEAN(81)  BEAN(82)  BEAN(83)  BEAN(84)
BEAN(85)  BEAN(86)  BEAN(87)  BEAN(88)  BEAN(89)
BEAN(90)  BEAN(91)  BEAN(92)  BEAN(93)  BEAN(94)
BEAN(95)  BEAN(96)  BEAN(97)  BEAN(98)  BEAN(99)
BEAN(100) BEAN(101) BEAN(102) BEAN(103) BEAN(104)
BEAN(105) BEAN(106) BEAN(107) BEAN(108) BEAN(109)
BEAN(110) BEAN(111) BEAN(112) BEAN(113) BEAN(114)
BEAN(115) BEAN(116) BEAN(117) BEAN(118) BEAN(119)
BEAN(120) BEAN(121) BEAN(122) BEAN(123) BEAN(124)
BEAN(125) BEAN(126) BEAN(127) BEAN(128) BEAN(129)

// 编译期断言：130 个 bean（> 旧定容量 128）全部被发现，数量精确
static_assert(auto_bean_count<>() == 130,
              "adaptive scan must discover all 130 beans");

int main(int argc, char**) {
    // 编译期断言已覆盖本用例；运行期入口保留（argc 守卫，不真起服务）
    if (argc > 200) return run(19002);
    return 0;
}
