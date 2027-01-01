#include "nurbs.hpp"
#include <math.h>
#include <stdlib.h>

namespace lam::nurbs {
namespace {
constexpr int max_order = 16;
constexpr int max_vertices = 262144;
constexpr int max_cuts = 8192;
constexpr const char* budget = "nurbs: subdivision, work or allocation limit exceeded";
constexpr const char* singular = "nurbs: singular weight, normal or nonfinite evaluation";

struct Vec {
    double x, y, z;
    Vec operator+(Vec b) const { return {x+b.x,y+b.y,z+b.z}; }
    Vec operator-(Vec b) const { return {x-b.x,y-b.y,z-b.z}; }
    Vec operator*(double s) const { return {x*s,y*s,z*s}; }
    double dot(Vec b) const { return x*b.x+y*b.y+z*b.z; }
    Vec cross(Vec b) const { return {y*b.z-z*b.y,z*b.x-x*b.z,x*b.y-y*b.x}; }
    double length() const { return hypot(hypot(x,y),z); }
    bool valid() const { return isfinite(x) && isfinite(y) && isfinite(z); }
    bool write(Values& out) const { return out.append(x) && out.append(y) && out.append(z); }
};
struct Axis {
    int n, k, offset;
    const double* knots;
    double lo, hi;
};
struct Basis {
    int first;
    double b[max_order], d[max_order];
};
struct Sample { Vec p, du, dv, normal; };

bool integer(double x, int lo, int hi) { return x>=lo && x<=hi && floor(x)==x; }

const char* read_axes(const Values& counts, const Values& orders, const Values& knots, const Values& ranges,
                      const Values& points, bool patch, ArrayList<Axis>& axes) {
    if (counts.empty() || (patch && counts.size()!=2) || counts.size()!=orders.size() ||
        (!ranges.empty() && ranges.size()!=2*counts.size())) return "nurbs: inconsistent order, range or control counts";
    size_t cursor=0, total=patch ? 1 : 0;
    for (size_t i=0; i<counts.size(); ++i) {
        if (!integer(counts[i],2,max_vertices) || !integer(orders[i],2,max_order) || orders[i]>counts[i])
            return "nurbs: order must be 2..16 and no larger than the control count";
        int n=(int)counts[i], k=(int)orders[i];
        if (cursor+n+k>knots.size()) return "nurbs: incomplete knot vector";
        const double* t=knots.data()+cursor;
        for (int j=1; j<n+k; ++j) {
            if (t[j]<t[j-1] || (j>=k && t[j]==t[j-k])) return "nurbs: invalid knot order or multiplicity";
            if (j>=k && j<n && t[j]==t[j-k+1])
                return "nurbs: discontinuous internal span requires separate geometry";
        }
        double lo=ranges.empty() ? t[k-1] : ranges[2*i], hi=ranges.empty() ? t[n] : ranges[2*i+1];
        if (!(t[k-1]<=lo && lo<hi && hi<=t[n]) || !isfinite(hi-lo)) return "nurbs: invalid parameter range";
        if (!axes.append({n,k,patch ? 0 : (int)total,t,lo,hi})) return budget;
        cursor+=n+k;
        total=patch ? total*n : total+n;
        if (total>max_vertices) return budget;
    }
    if (cursor!=knots.size() || points.size()!=3*total) return "nurbs: wrong knot or point count";
    return nullptr;
}

// Cox-de Boor on a single nonempty span. Propagate derivatives through the same recurrence.
Basis basis(const Axis& a, double u, bool left=false) {
    const double* t=a.knots;
    int l=a.k-1, r=a.n;
    while (l+1<r) {
        int m=(l+r)/2;
        if (t[m]<u || (t[m]==u && !left && u!=a.hi)) l=m;
        else r=m;
    }
    Basis out={};
    out.first=l-a.k+1;
    out.b[0]=1;
    for (int j=1;j<a.k;++j) {
        double saved=0, dsaved=0;
        for (int i=0;i<j;++i) {
            double lower=t[l+1-j+i], upper=t[l+1+i];
            double b=out.b[i]/(upper-lower), d=out.d[i]/(upper-lower);
            out.b[i]=saved+(upper-u)*b;
            out.d[i]=dsaved+(upper-u)*d-b;
            saved=(u-lower)*b;
            dsaved=(u-lower)*d+b;
        }
        out.b[j]=saved;
        out.d[j]=dsaved;
    }
    return out;
}

struct Surface {
    const Axis& u;
    const Axis* v;
    const Values& points;
    const Values* weights;
    bool trim;
    int& work;

    bool eval(double x, double y, Sample& s, bool left_u=false, bool left_v=false) const {
        int vk=v ? v->k : 1;
        if ((work-=u.k*vk)<0) return false;
        Basis a=basis(u,x,left_u), b={};
        if (v) b=basis(*v,y,left_v);
        else b.b[0]=1;
        double w=0, wu=0, wv=0;
        s={};
        for (int i=0;i<u.k;++i) for (int j=0;j<vk;++j) {
            int k=v ? (a.first+i)*v->n+b.first+j : u.offset+a.first+i;
            Vec p={points[3*k],points[3*k+1],points[3*k+2]};
            double h=trim ? p.z : weights && !weights->empty() ? (*weights)[k] : 1;
            if (trim) p.z=0;
            else p=p*h;
            double f=a.b[i]*b.b[j], fu=a.d[i]*b.b[j], fv=a.b[i]*b.d[j];
            w+=h*f; wu+=h*fu; wv+=h*fv;
            s.p=s.p+p*f; s.du=s.du+p*fu; s.dv=s.dv+p*fv;
        }
        if (!(w>0) || !isfinite(w)) return false;
        s.p=s.p*(1/w);
        s.du=(s.du-s.p*wu)*(1/w);
        s.dv=(s.dv-s.p*wv)*(1/w);
        if (v) {
            Vec c=s.du.cross(s.dv);
            double length=c.length();
            if (!(length>0) || !isfinite(length)) return false;
            s.normal=c*(1/length);
        }
        return s.p.valid() && s.du.valid() && s.dv.valid() && s.normal.valid();
    }
};

const char* validate_form(const Source& g, const ArrayList<Axis>& axes, int dir) {
    double form=g.forms[dir];
    if (!integer(form,0,2)) return "nurbs: unknown patch form";
    if (!form) return nullptr;
    const Axis& a=axes[dir];
    int repeat=form==1 ? 1 : a.k-1;
    int stride=dir ? 1 : axes[1].n;
    for (int i=0;i<repeat;++i) for (int j=0;j<axes[1-dir].n;++j) {
        int p=i*stride+j*(dir ? axes[1].n : 1), q=p+(a.n-repeat)*stride;
        for (int c=0;c<3;++c) if (g.points[p*3+c]!=g.points[q*3+c])
            return "nurbs: closed or periodic control seam mismatch";
        if (!g.weights.empty() && g.weights[p]!=g.weights[q]) return "nurbs: seam weight mismatch";
    }
    if (form==2) for (int i=0;i<2*repeat;++i) {
        int j=i+a.n-repeat;
        double first=a.knots[i+1]-a.knots[i], last=a.knots[j+1]-a.knots[j];
        if (fabs(first-last)>1e-12*fmax(first,last)) return "nurbs: periodic knot spacing mismatch";
    }
    return nullptr;
}

struct Quality {
    double distance, angle;
    int depth;
    double deviation=0, turn=0;
};

bool split_edge(const Sample& a, const Sample& b, const Sample& m, Quality& quality, bool patch, double f=0.5) {
    double d=(m.p-(a.p*(1-f)+b.p*f)).length();
    double angle=0;
    if (patch) {
        double dot=fmin(a.normal.dot(m.normal),b.normal.dot(m.normal));
        angle=acos(fmax(-1,fmin(1,dot)));
    }
    if (d>quality.distance || angle>quality.angle) return true;
    quality.deviation=fmax(quality.deviation,d);
    quality.turn=fmax(quality.turn,angle);
    return false;
}

struct Edge { Vec a,b; };
using Edges = ArrayList<Edge>;

double at_y(const Edge& e,double y) {
    if (y==e.a.y) return e.a.x;
    if (y==e.b.y) return e.b.x;
    return e.a.x+(e.b.x-e.a.x)*((y-e.a.y)/(e.b.y-e.a.y));
}

bool inside(const Edges& edges,double x,double y) {
    if (edges.empty()) return true;
    bool in=false;
    for (const Edge& e:edges) {
        if (e.a.y==e.b.y && y==e.a.y && x>=fmin(e.a.x,e.b.x) && x<=fmax(e.a.x,e.b.x)) return true;
        if (y<fmin(e.a.y,e.b.y) || y>fmax(e.a.y,e.b.y) || e.a.y==e.b.y) continue;
        double crossing=at_y(e,y);
        if (x==crossing) return true;
        if ((e.a.y>y)!=(e.b.y>y) && x<crossing) in=!in;
    }
    return in;
}

// Trim control points are homogeneous (uw,vw,w). Refine using error on the lifted surface too.
const char* flatten_trim(const Surface& surface,const Surface& curve,double lo,double hi,Vec a,Vec b,
                         double tolerance,int depth,Edges& edges) {
    Vec m={};
    double t=lo+(hi-lo)*0.5;
    bool split=false;
    // A cubic inflection can pass through the chord midpoint.
    for (int i=1;i<=3;++i) {
        double f=i*0.25;
        Sample sample,pm,chord;
        if (!curve.eval(lo+(hi-lo)*f,0,sample)) return singular;
        Vec p=sample.p,c=a*(1-f)+b*f;
        if (i==2) m=p;
        if (p.x<surface.u.lo || p.x>surface.u.hi || p.y<surface.v->lo || p.y>surface.v->hi)
            return "nurbs: trim outside patch";
        if (!surface.eval(p.x,p.y,pm) || !surface.eval(c.x,c.y,chord)) return singular;
        if ((pm.p-chord.p).length()>tolerance) split=true;
    }
    if (split) {
        if (depth<=0) return budget;
        if (auto err=flatten_trim(surface,curve,lo,t,a,m,tolerance,depth-1,edges)) return err;
        return flatten_trim(surface,curve,t,hi,m,b,tolerance,depth-1,edges);
    }
    if ((a-b).length()==0) return "nurbs: degenerate trim edge";
    return edges.size()<4096 && edges.append({a,b}) ? nullptr : budget;
}

double orient(Vec a,Vec b,Vec c) {
    return (b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x);
}

const char* build_trims(const Source& g,const Surface& s,Quality& q,Edges& edges) {
    if (g.loops.empty()) {
        if (g.trim_counts.size()+g.trim_orders.size()+g.trim_knots.size()+g.trim_ranges.size()+g.trim_points.size())
            return "nurbs: missing trim loop counts";
        return nullptr;
    }
    if (!s.v) return "nurbs: only patches can be trimmed";
    ArrayList<Axis> curves;
    if (auto err=read_axes(g.trim_counts,g.trim_orders,g.trim_knots,g.trim_ranges,g.trim_points,false,curves)) return err;
    for (size_t i=2;i<g.trim_points.size();i+=3)
        if (!(g.trim_points[i]>0)) return "nurbs: trim weights must be positive";
    size_t cursor=0;
    for (double count:g.loops) {
        if (!integer(count,1,4096) || cursor+count>curves.size()) return "nurbs: invalid trim counts";
        size_t first=edges.size();
        double eps=1e-10*fmax(s.u.hi-s.u.lo,s.v->hi-s.v->lo);
        for (int i=0;i<count;++i) {
            const Axis& a=curves[cursor++];
            Surface trim={a,nullptr,g.trim_points,nullptr,true,s.work};
            for (int k=a.k-1;k<a.n;++k) {
                double lo=fmax(a.lo,a.knots[k]),hi=fmin(a.hi,a.knots[k+1]);
                if (lo>=hi) continue;
                Sample p,r;
                if (!trim.eval(lo,0,p) || !trim.eval(hi,0,r)) return singular;
                Vec endpoints[]={p.p,r.p};
                for (Vec point : endpoints) {
                    if (point.x<s.u.lo || point.x>s.u.hi || point.y<s.v->lo || point.y>s.v->hi)
                        return "nurbs: trim endpoint outside patch";
                }
                if (edges.size()>first) {
                    if ((p.p-edges.back().b).length()>eps) return "nurbs: disconnected trim curves";
                    p.p=edges.back().b;
                }
                if (auto err=flatten_trim(s,trim,lo,hi,p.p,r.p,q.distance,q.depth,edges)) return err;
            }
        }
        if (edges.size()-first<3 || (edges.back().b-edges[first].a).length()>eps)
            return "nurbs: open trim loop";
        edges.back().b=edges[first].a;
        double area=0;
        for (size_t i=first;i<edges.size();++i) {
            Edge e=edges[i];
            area+=orient({},e.a,e.b);
            for (size_t j=0;j<i;++j) {
                if (j>=first && (j+1==i || (j==first && i+1==edges.size()))) continue;
                Edge f=edges[j];
                if (fmax(e.a.x,e.b.x)<fmin(f.a.x,f.b.x) || fmax(f.a.x,f.b.x)<fmin(e.a.x,e.b.x) ||
                    fmax(e.a.y,e.b.y)<fmin(f.a.y,f.b.y) || fmax(f.a.y,f.b.y)<fmin(e.a.y,e.b.y)) continue;
                if (orient(e.a,e.b,f.a)*orient(e.a,e.b,f.b)<=0 && orient(f.a,f.b,e.a)*orient(f.a,f.b,e.b)<=0)
                    return "nurbs: crossing or touching trim loops";
            }
        }
        if (!isfinite(area) || area==0) return "nurbs: zero area trim";
    }
    return cursor==curves.size() ? nullptr : "nurbs: unused trim curve";
}

struct Mesh {
    const Surface& surface;
    Result& out;
    double index;

    const char* vertex(double u,double v,bool left_u=false,bool left_v=false) {
        const auto& s=surface;
        Sample p;
        if (!s.eval(u,v,p,left_u,left_v)) return s.work<0 ? budget : singular;
        if (out.positions.size()/3>=max_vertices || !p.p.write(out.positions) ||
            !out.parameters.append(u) || !out.parameters.append(s.v ? v : index)) return budget;
        if (s.v && (!p.normal.write(out.normals) || !out.uv.append((u-s.u.lo)/(s.u.hi-s.u.lo)) ||
            !out.uv.append((v-s.v->lo)/(s.v->hi-s.v->lo)))) return budget;
        return nullptr;
    }
    bool triangle(uint32_t a,uint32_t b,uint32_t c) {
        return out.indices.append(a) && out.indices.append(b) && out.indices.append(c);
    }
};

// Use a shared rectilinear grid so adjacent spans agree on edge splits.
double step(double a,double b,int i,int n) {
    return i==n ? b : a+(b-a)*(double(i)/n);
}
bool cuts(const Axis& a,int steps,Values& grid) {
    grid.clear();
    if (!grid.append(a.lo)) return false;
    for (int j=a.k-1;j<a.n;++j) {
        double l=fmax(a.lo,a.knots[j]),h=fmin(a.hi,a.knots[j+1]);
        if (l>=h) continue;
        for (int i=1;i<=steps;++i) {
            double x=step(l,h,i,steps);
            if (x<=grid.back() || grid.size()>=max_vertices || !grid.append(x)) return false;
        }
    }
    return true;
}

const char* refine(const Surface& s,Quality& q,Values& xs,Values& ys) {
    for (int level=0;level<=q.depth;++level) {
        if (!cuts(s.u,1<<level,xs) || (s.v && !cuts(*s.v,1<<level,ys))) return budget;
        if (s.v && xs.size()*ys.size()>max_vertices) return budget;
        bool split=false;
        Quality current={q.distance,q.angle,q.depth};
        for (size_t i=1;i<xs.size() && !split;++i) {
            double x=xs[i-1],r=xs[i],mx=x+(r-x)*0.5;
            if (!s.v) {
                Sample a,b,m;
                if (!s.eval(x,0,a) || !s.eval(r,0,b,true)) return s.work<0 ? budget : singular;
                for (int k=1;k<=3 && !split;++k) {
                    if (!s.eval(step(x,r,k,4),0,m)) return s.work<0 ? budget : singular;
                    split=split_edge(a,b,m,current,false,k*0.25);
                }
                continue;
            }
            for (size_t j=1;j<ys.size() && !split;++j) {
                double y=ys[j-1],t=ys[j],my=y+(t-y)*0.5;
                Sample corners[4];
                if (!s.eval(x,y,corners[0]) || !s.eval(r,y,corners[1],true) ||
                    !s.eval(r,t,corners[2],true,true) || !s.eval(x,t,corners[3],false,true))
                    return s.work<0 ? budget : singular;
                double px[]={mx,r,mx,x,mx},py[]={y,my,t,my,my};
                for (int k=0;k<5;++k) {
                    Sample m;
                    if (!s.eval(px[k],py[k],m,k==1,k==2)) return s.work<0 ? budget : singular;
                    if (split_edge(corners[k%4],corners[k==4 ? 2 : (k+1)%4],m,current,true)) {
                        split=true;
                        break;
                    }
                }
            }
        }
        if (!split) {
            q.deviation=fmax(q.deviation,current.deviation);
            q.turn=fmax(q.turn,current.turn);
            return nullptr;
        }
    }
    return "nurbs: tolerance unmet at maximum depth";
}

// At degree-fold internal knots retain both one-sided normals at the same position.
bool crease_grid(const Axis& axis,const Values& grid,Values& out) {
    int j=axis.k;
    for (double x:grid) {
        while (j<axis.n && axis.knots[j]<x) ++j;
        if (x>axis.lo && x<axis.hi && j+axis.k-2<axis.n &&
            axis.knots[j+axis.k-2]==x && !out.append(x)) return false;
        if (!out.append(x)) return false;
    }
    return true;
}

const char* draw_grid(Mesh& mesh,const Values& u,const Values& v) {
    uint32_t base=mesh.out.positions.size()/3;
    if (v.empty()) {
        for (size_t i=0;i<u.size();++i) {
            if (auto err=mesh.vertex(u[i],0)) return err;
            if (i && (!mesh.out.indices.append(base+i-1) || !mesh.out.indices.append(base+i))) return budget;
        }
        return nullptr;
    }
    Values xs,ys;
    if (!crease_grid(mesh.surface.u,u,xs) || !crease_grid(*mesh.surface.v,v,ys) ||
        xs.size()*ys.size()>max_vertices) return budget;
    for (size_t j=0;j<ys.size();++j) for (size_t i=0;i<xs.size();++i) {
        bool left=i+1<xs.size() && xs[i+1]==xs[i], bottom=j+1<ys.size() && ys[j+1]==ys[j];
        if (auto err=mesh.vertex(xs[i],ys[j],left,bottom)) return err;
        if (i && j && xs[i]!=xs[i-1] && ys[j]!=ys[j-1]) {
            uint32_t d=base+j*xs.size()+i,a=d-xs.size()-1;
            if (!mesh.triangle(a,a+1,d) || !mesh.triangle(a,d,d-1)) return budget;
        }
    }
    return nullptr;
}

struct Crossing { double x; const Edge* edge; };
int compare_double(const void* a,const void* b) {
    double x=*(const double*)a,y=*(const double*)b;
    return (x>y)-(x<y);
}

// Slice at every trim endpoint and grid intersection. Inside each strip the ordered
// boundaries cannot cross, and each kept interval is a convex trapezoid.
const char* draw_trimmed(Mesh& mesh,const Values& xs,Values& ys,const Edges& edges) {
    if (xs.size()*edges.size()>4000000) return budget;
    for (const Edge& e:edges) {
        if (!ys.append(e.a.y)) return budget;
        for (double x:xs) if (x>fmin(e.a.x,e.b.x) && x<fmax(e.a.x,e.b.x)) {
            double y=e.a.y+(e.b.y-e.a.y)*((x-e.a.x)/(e.b.x-e.a.x));
            if (ys.size()>=max_cuts || !ys.append(y)) return budget;
        }
    }
    if (ys.size()*(xs.size()+edges.size())>20000000) return budget;
    qsort(ys.data(),ys.size(),sizeof(double),compare_double);
    ArrayList<Crossing> hits;
    Values lower,upper;
    double eps=1e-12*(xs.back()-xs[0]);
    for (size_t j=1;j<ys.size();++j) {
        double lo=ys[j-1],hi=ys[j],mid=lo+(hi-lo)*0.5;
        if (hi==lo) continue;
        hits.clear(); lower.clear(); upper.clear();
        for (const Edge& e:edges) {
            if (e.a.y==lo && !lower.append(e.a.x)) return budget;
            if (e.a.y==hi && !upper.append(e.a.x)) return budget;
            if ((e.a.y>mid)!=(e.b.y>mid) && !hits.append({at_y(e,mid),&e})) return budget;
        }
        if (hits.size()%2) return "nurbs: ambiguous trim crossings";
        if (!hits.size()) continue;
        qsort(hits.data(),hits.size(),sizeof(Crossing),compare_double);
        if (lower.size()>1) qsort(lower.data(),lower.size(),sizeof(double),compare_double);
        if (upper.size()>1) qsort(upper.data(),upper.size(),sizeof(double),compare_double);
        if ((mesh.surface.work-=int(hits.size()*xs.size()))<0) return budget;
        for (size_t k=0;k<hits.size();k+=2) {
            const Edge& l=*hits[k].edge;
            const Edge& r=*hits[k+1].edge;
            for (size_t i=1;i<xs.size();++i) {
                if ((mesh.surface.work-=int(lower.size()+upper.size()))<0) return budget;
                double a=fmax(xs[i-1],at_y(l,lo)), b=fmin(xs[i],at_y(r,lo));
                double c=fmax(xs[i-1],at_y(l,hi)), d=fmin(xs[i],at_y(r,hi));
                if (b-a<=eps && d-c<=eps) continue;
                if (b<a-eps || d<c-eps) return "nurbs: unresolved trim intersection";
                // Include extra vertices on adjoining strips to prevent T-junctions.
                uint32_t center=mesh.out.positions.size()/3;
                if (auto err=mesh.vertex((a+b+c+d)/4,mid)) return err;
                if (auto err=mesh.vertex(a,lo)) return err;
                for (double x:lower) if (x>a+eps && x<b-eps) {
                    if (auto err=mesh.vertex(x,lo)) return err;
                    a=x;
                }
                if (b-a>eps) if (auto err=mesh.vertex(b,lo,true)) return err;
                if (auto err=mesh.vertex(d,hi,true,true)) return err;
                for (size_t z=upper.size();z>0;--z) if (upper[z-1]>c+eps && upper[z-1]<d-eps) {
                    if (auto err=mesh.vertex(upper[z-1],hi,false,true)) return err;
                    d=upper[z-1];
                }
                if (d-c>eps) if (auto err=mesh.vertex(c,hi,false,true)) return err;
                uint32_t end=mesh.out.positions.size()/3;
                for (uint32_t p=center+1;p<end;++p)
                    if (!mesh.triangle(center,p,p+1==end ? center+1 : p+1)) return budget;
            }
        }
    }
    return mesh.out.indices.empty() ? "nurbs: trim has no area" : nullptr;
}

// solve S(u,v) = origin + t*direction without renormalizing the caller's ray.
const char* snap_surface(const Surface& s,const Edges& trims,const PickSeed& seed,double tolerance,Result& out) {
    const Vec origin={seed.origin[0],seed.origin[1],seed.origin[2]};
    const Vec ray={seed.direction[0],seed.direction[1],seed.direction[2]};
    double u=0,v=0,t=seed.distance;
    for (int i=0;i<3;++i) {
        u+=seed.weights[i]*seed.parameters[i][0];
        v+=seed.weights[i]*seed.parameters[i][1];
    }
    constexpr int max_steps=10;
    for (int step=0;step<=max_steps;++step) {
        if (!isfinite(t) || !(u>=s.u.lo && u<=s.u.hi && v>=s.v->lo && v<=s.v->hi)) return nullptr;
        Sample p;
        if (!s.eval(u,v,p)) return s.work<0 ? budget : singular;
        Vec delta=origin+ray*t-p.p;
        double residual=delta.length();
        if (residual<=tolerance) {
            if (t<0 || !inside(trims,u,v)) return nullptr;
            if (!p.p.write(out.positions) || !p.normal.write(out.normals) ||
                !out.stats.append(u) || !out.stats.append(v) || !out.stats.append(t) ||
                !out.stats.append(residual)) return budget;
            return nullptr;
        }
        if (step==max_steps || !isfinite(residual) || fabs(p.normal.dot(ray))<1e-10) return nullptr;
        Vec cross=p.du.cross(p.dv);
        double det=cross.dot(ray);
        if (det==0 || !isfinite(det)) return nullptr;
        u+=delta.dot(p.dv.cross(ray))/det;
        v+=delta.dot(ray.cross(p.du))/det;
        t-=delta.dot(cross)/det;
    }
    return nullptr;
}

} // namespace

const char* process(const Source& g,const Values& request,Result& out,const PickSeed* seed) {
    if (request.size()<2 || !integer(request[0],0,1) || !integer(request[1],0,3))
        return "nurbs: invalid operation";
    bool patch=request[0]!=0;
    int op=(int)request[1], work=120000000;
    if (op==3 && (!patch || !seed || request.size()!=3 || !isfinite(request[2]) || request[2]<=0))
        return "nurbs: invalid precision pick";
    ArrayList<Axis> axes;
    if (auto err=read_axes(g.counts,g.orders,g.knots,g.ranges,g.points,patch,axes)) return err;
    if (!g.weights.empty() && 3*g.weights.size()!=g.points.size()) return "nurbs: wrong weight count";
    for (double w:g.weights) if (!(w>0)) return "nurbs: weights must be positive";
    if (!g.forms.empty()) {
        if (!patch || g.forms.size()!=2) return "nurbs: invalid forms";
        for (int d=0;d<2;++d) if (auto err=validate_form(g,axes,d)) return err;
    }
    Quality q={0.001,0.15,10};
    if (op==2) {
        if (request.size()!=5 || request[2]<=0 || request[3]<=0 || request[3]>3.141592653589794 ||
            !integer(request[4],0,16)) return "nurbs: invalid tessellation options";
        q={request[2],request[3],(int)request[4]};
    }
    Edges edges;
    Surface first={axes[0],patch ? &axes[1] : nullptr,g.points,&g.weights,false,work};
    if (auto err=build_trims(g,first,q,edges)) return err;
    if (op==0) return nullptr;
    if (op==3) return snap_surface(first,edges,*seed,request[2],out);
    size_t count=patch ? 1 : axes.size();
    if (op==1 && (request.size()!=5 || !integer(request[2],0,count-1)))
        return "nurbs: invalid curve index";
    Values xs,ys;
    for (size_t i=0;i<count;++i) {
        Surface s={axes[i],first.v,g.points,&g.weights,false,work};
        if (op==1) {
            if (i!=request[2]) continue;
            double u=request[3],v=request[4];
            if (u<s.u.lo || u>s.u.hi || (patch && (v<s.v->lo || v>s.v->hi)))
                return "nurbs: parameter out of range";
            Sample p;
            if (!s.eval(u,v,p)) return singular;
            if (!p.p.write(out.positions) || !p.normal.write(out.normals) || !p.du.write(out.uv) ||
                !p.dv.write(out.parameters) || !out.stats.append(inside(edges,u,v))) return budget;
            return nullptr;
        }
        if (auto err=refine(s,q,xs,ys)) return err;
        Mesh mesh={s,out,double(i)};
        if (auto err=edges.empty() ? draw_grid(mesh,xs,ys) : draw_trimmed(mesh,xs,ys,edges)) return err;
    }
    return out.stats.append(q.deviation) && out.stats.append(q.turn) ? nullptr : budget;
}
} // namespace lam::nurbs
