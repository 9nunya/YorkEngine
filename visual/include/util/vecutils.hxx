//
// Created by Nunya Bidness on 11/2/26.
//

#ifndef YORK_VECUTILS_HXX
#define YORK_VECUTILS_HXX
#include <vector>

namespace york::util {

    template<typename T>
    static void findAndErase(std::vector<T>& vec, T elem) {
        auto thisisit =
            std::find(vec.begin(), vec.end(), elem);
        if (thisisit != vec.end()) vec.erase(thisisit);
    }

}

#endif //YORK_VECUTILS_HXX
