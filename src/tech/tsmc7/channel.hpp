#pragma once
#include "tech/tsmc7/grid.hpp"
namespace stdgen::n7 {
struct ChannelNet {
    std::string name;
    bool pin;
    std::vector<std::vector<std::pair<int,int>>> contacts;
};
std::vector<ChannelNet> channel_contacts(const Cell&,const Placement&);
bool search_channel(const Cell&,const Config&,Placement&,std::vector<NetRoute>&,std::vector<std::string>* steps=nullptr,
                    int initial_seconds=220,int refine_seconds=525);
using ChannelCheck=std::function<bool(const Placement&,const std::vector<NetRoute>&)>;
enum class ChannelVias { Native, Sparse };
std::vector<NetRoute> route_channel(Placement&,const std::vector<ChannelNet>&,unsigned milliseconds,std::vector<int>* conflicts=nullptr,int max_m2_nets=-1,
                                    const std::pair<std::string,int>* anchor=nullptr,const ChannelCheck& check={},bool library_neighbors=false,
                                    ChannelVias vias=ChannelVias::Native);
}
