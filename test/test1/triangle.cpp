#include <iostream>
int main()
{
    char c;
    std::cin >> c;
    for (int i = 1; i <= 3; i++)
    {
        for (
            int j = 1; j <= 3 - i;
            j++) // 输出空格，第i行单侧有3-i个空格，因为总宽度为5，第i行有2*i-1个字符，左右对称，左边空格数为（5-（2*i-1））/2
                 // = 3-i
            std::cout << ' ';
        for (int j = 1; j <= 2 * i - 1; j++) // 输出字符，第i行有2*i-1个字符
            std::cout << c;
        std::cout << '\n';
    }
    return 0;
}