/*
 * @Author: 675naturalcommon 653300386@qq.com
 * @Date: 2026-04-15 11:20:58
 * @LastEditors: 675naturalcommon 653300386@qq.com
 * @LastEditTime: 2026-11-13 13:06:29
 * @FilePath: \C++\Class\encapsulate.cpp
 * @Description: 这是默认设置,请设置`customMade`, 打开koroFileHeader查看配置 进行设置:
 * https://github.com/OBKoro1/koro1FileHeader/wiki/%E9%85%8D%E7%BD%AE
 */
#include <iostream>
using namespace std;

// 设计一个圆类，求圆的周长
#define PI 3.1415926

class Circle
{
public:
    // 属性：半径
    int _r;
    // 行为：求周长
    double perimeter()
    {
        return 2 * PI * _r;
    }

private:
};

int main()
{
    // 通过圆类，创建具体的圆（对象）
    Circle c1;
    // 给圆对象的属性赋值
    c1._r = 10;

    cout << "Circle c1 perimeter: " << c1.perimeter() << endl;

    return 0;
}