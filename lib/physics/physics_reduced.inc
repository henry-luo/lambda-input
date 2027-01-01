// World-oriented spatial vectors at each mass centre, linear part first.
// A motion shift X adds omega cross r. Its dual transfers a force to the parent.
typedef struct PSpatial { PhysicsVec v,w; } PSpatial;
typedef struct PInertia { PSpatial column[6]; } PInertia;
typedef struct PLink {
    PJoint* joint;
    struct PLink* parent;
    size_t offset,first,next;
    unsigned count,axis[6];
    double q[6],speed[6],effort[6],rhs[6],delta[6],factor[6][6];
    PhysicsVec r,tip;
    PhysicsQuat frame;
    PSpatial s[6],u[6],velocity,c,bias,force,acc;
    PInertia inertia,articulated,composite;
} PLink;

static PSpatial psaxis(unsigned i) {
    return (PSpatial){i<3?pbase(i):pv(0,0,0),i<3?pv(0,0,0):pbase(i-3)};
}
static double psdot(PSpatial a,PSpatial b) {return pdot(a.v,b.v)+pdot(a.w,b.w);}
static PSpatial psadd(PSpatial a,PSpatial b,double k) {
    return (PSpatial){padd(a.v,pmul(b.v,k)),padd(a.w,pmul(b.w,k))};
}
static PSpatial psup(PSpatial f,PhysicsVec r) {f.w=padd(f.w,pcross(r,f.v));return f;}
static PSpatial psdown(PSpatial v,PhysicsVec r) {v.v=padd(v.v,pcross(v.w,r));return v;}
static PSpatial psmul(const PInertia* m,PSpatial x) {
    PSpatial y={0};
    for(unsigned j=0;j<6;j++)y=psadd(y,m->column[j],psdot(psaxis(j),x));
    return y;
}
static void psaccumulate(PInertia* parent,const PInertia* child,PhysicsVec r) {
    for(unsigned j=0;j<6;j++) {
        PSpatial column=psup(psmul(child,psdown(psaxis(j),r)),r);
        parent->column[j]=psadd(parent->column[j],column,1);
    }
}
static bool pred_axis(const PhysicsJointDesc* d,unsigned k,double* locked) {
    *locked=0;
    if(d->kind==PHYSICS_JOINT_SIX_DOF) {
        const PhysicsJointAxis* a=d->axes+k;
        if(!a->has_lower||!a->has_upper||a->lower!=a->upper)return true;
        *locked=a->lower;return false;
    }
    if(d->kind==PHYSICS_JOINT_SPHERICAL||d->kind==PHYSICS_JOINT_CONE_TWIST)return k>=3;
    if((d->kind==PHYSICS_JOINT_PRISMATIC&&k==0)||(d->kind==PHYSICS_JOINT_HINGE&&k==3)) {
        if(!d->limit_enabled||d->lower_limit!=d->upper_limit)return true;
        *locked=d->lower_limit;
    }
    return false;
}
static bool pred_tree(PhysicsWorld* w,PhysicsError* e) {
    if(!w->d.reduced)return true;
    size_t n=w->d.body_count;
    if(!w->links)w->links=mem_calloc(n+1,sizeof(PLink),MEM_CAT_EVAL);
    if(!w->order)w->order=mem_calloc(n+1,sizeof(size_t),MEM_CAT_EVAL);
    if(!w->links||!w->order)return pfail(w,e,"reduced tree allocation failed",0);
    memset(w->links,0,n*sizeof(PLink));w->dofs=0;
    for(size_t i=0;i<n;i++) {
        w->links[i].first=SIZE_MAX;
        if(w->bodies[i].d.ccd)return pfail(w,e,"reduced worlds require discrete contacts",w->bodies[i].d.id);
    }
    for(size_t i=w->d.joint_count;i-->0;) {
        PJoint* j=w->joints+i;
        if(!pjoint_active(j)||j->d.kind==PHYSICS_JOINT_DISTANCE)continue;
        PLink *a=w->links+j->a,*b=w->links+j->b;
        if(b->parent||!w->bodies[j->b].inverse_mass||j->d.break_force||j->d.break_torque)
            return pfail(w,e,"reduced tree needs one unbreakable parent per dynamic child (body-b)",j->d.id);
        b->parent=a;b->joint=j;b->next=a->first;a->first=j->b;
    }
    size_t end=0;
    for(size_t i=0;i<n;i++)if(!w->links[i].parent)w->order[end++]=i;
    for(size_t i=0;i<end;i++) {
        size_t idx=w->order[i];PLink* l=w->links+idx;
        l->offset=w->dofs;
        if(w->bodies[idx].inverse_mass)for(unsigned k=0;k<6;k++) {
            if(!l->joint||pred_axis(&l->joint->d,k,l->q+k))l->axis[l->count++]=k;
        }
        w->dofs+=l->count;
        for(size_t child=l->first;child!=SIZE_MAX;child=w->links[child].next)w->order[end++]=child;
    }
    return end==n||pfail(w,e,"cycle in reduced articulation",0);
}
size_t physics_dofs(const PhysicsWorld* w) {return w?w->dofs:0;}
bool physics_efforts(PhysicsWorld* w,size_t count,const double* effort,PhysicsError* e) {
    if(!w||!w->d.reduced||w->faulted||count!=w->dofs||(!effort&&count))return pfail(w,e,"invalid generalized effort count",0);
    for(size_t i=0;i<count;i++)if(!isfinite(effort[i]))return pfail(w,e,"nonfinite generalized effort",0);
    for(size_t i=0;i<w->d.body_count;i++) {
        PLink* l=w->links+i;
        for(unsigned j=0;j<l->count;j++)l->effort[j]=effort[l->offset+j];
    }
    return true;
}
static PhysicsVec pred_vec(const double* v) {return pv(v[0],v[1],v[2]);}
// SO(3) left Jacobian and its directional derivative for a rotation-vector chart.
static PhysicsVec pred_rotation(PhysicsVec p,PhysicsVec v,bool derivative) {
    double t=plen(p),s=t*t,h=pdot(p,v);
    double a=t<.001?.5-s/24+s*s/720:(1-cos(t))/s;
    double b=t<.001?1.0/6-s/120+s*s/5040:(1-sin(t)/t)/s;
    PhysicsVec x=pcross(p,v),y=pcross(p,x);
    if(!derivative)return padd(v,padd(pmul(x,a),pmul(y,b)));
    double da=t<.001?-1.0/12+s/180:(sin(t)/t-2*a)/s;
    double db=t<.001?-1.0/60+s/1260:(a-3*b)/s;
    return padd(pmul(pcross(v,x),b),pmul(padd(pmul(x,da),pmul(y,db)),h));
}
static void pred_basis(PhysicsWorld* w,size_t i) {
    PLink* l=w->links+i;PBody* b=w->bodies+i;
    if(l->joint) {
        PJoint* j=l->joint;PBody* a=w->bodies+j->a;
        l->frame=pqmul(a->d.pose.rotation,j->d.frame_a.rotation);
        l->tip=prot(b->d.pose.rotation,psub(b->com,j->d.frame_b.position));
        l->r=psub(pcentre(b),pcentre(a));
    }
    for(unsigned k=0;k<l->count;k++) {
        unsigned axis=l->axis[k];PSpatial s=psaxis(axis);
        if(l->joint) {
            s.w=prot(l->frame,pred_rotation(pred_vec(l->q+3),s.w,false));
            s.v=padd(prot(l->frame,s.v),pcross(s.w,l->tip));
        }
        l->s[k]=s;
    }
}
static void pred_pose(PBody* b,PBody* parent,PLink* l) {
    PhysicsJointDesc* d=&l->joint->d;
    PhysicsPose relative={pred_vec(l->q),pintegrate((PhysicsQuat){0,0,0,1},pred_vec(l->q+3),1)};
    b->d.pose=pcompose(pcompose(parent->d.pose,d->frame_a),pcompose(relative,ppose_inverse(d->frame_b)));
    pqnorm(&b->d.pose.rotation);
}
static void pred_velocity(PLink* l,PBody* b,bool write) {
    PSpatial v=l->parent?psdown(l->parent->velocity,l->r):(PSpatial){0};
    if(!b->inverse_mass)v=(PSpatial){b->d.velocity,b->d.angular_velocity};
    for(unsigned k=0;k<l->count;k++)v=psadd(v,l->s[k],l->speed[k]);
    l->velocity=v;
    if(write){b->d.velocity=v.v;b->d.angular_velocity=v.w;}
}
// Eliminate the local joint block. Only this factor is bounded by six.
// The number of independent coordinates across the tree is dynamic.
static bool pred_factor(PhysicsWorld* w,PhysicsError* e) {
    for(size_t n=w->d.body_count;n-->0;) {
        size_t i=w->order[n];PLink* l=w->links+i;
        for(unsigned k=0;k<l->count;k++) {
            l->u[k]=psmul(&l->articulated,l->s[k]);
            for(unsigned j=0;j<=k;j++) {
                double x=psdot(l->s[j],l->u[k]);
                for(unsigned m=0;m<j;m++)x-=l->factor[k][m]*l->factor[j][m];
                if(!isfinite(x)||(j==k&&x<=0))return pfail(w,e,"singular articulated inertia",w->bodies[i].d.id);
                l->factor[k][j]=k==j?sqrt(x):x/l->factor[j][j];
            }
        }
        if(!l->parent)continue;
        for(unsigned col=0;col<6;col++) {
            double x[6];
            for(unsigned k=0;k<l->count;k++)x[k]=psdot(l->u[k],psaxis(col));
            psymmetric_solve(l->count,l->factor,x);
            PSpatial* dst=l->articulated.column+col;
            for(unsigned k=0;k<l->count;k++)*dst=psadd(*dst,l->u[k],-x[k]);
        }
        psaccumulate(&l->parent->articulated,&l->articulated,l->r);
    }
    return true;
}
// ABA force and acceleration sweeps. With zero velocity bias the same
// factors give the exact constrained velocity response to a spatial impulse.
static void pred_aba(PhysicsWorld* w,bool dynamics,const double* effort) {
    for(size_t n=w->d.body_count;n-->0;) {
        PLink* l=w->links+w->order[n];
        for(unsigned k=0;k<l->count;k++) {
            double tau=dynamics?(effort?effort[l->offset+k]:l->effort[k]):0;
            l->rhs[k]=tau-psdot(l->s[k],l->force);
        }
        if(l->parent) {
            PSpatial f=l->force;
            if(dynamics)f=psadd(f,psmul(&l->articulated,l->c),1);
            memcpy(l->delta,l->rhs,sizeof(l->rhs));psymmetric_solve(l->count,l->factor,l->delta);
            for(unsigned k=0;k<l->count;k++)f=psadd(f,l->u[k],l->delta[k]);
            l->parent->force=psadd(l->parent->force,psup(f,l->r),1);
        }
    }
    for(size_t n=0;n<w->d.body_count;n++) {
        PLink* l=w->links+w->order[n];
        PSpatial a=l->parent?psdown(l->parent->acc,l->r):(PSpatial){0};
        if(dynamics)a=psadd(a,l->c,1);
        for(unsigned k=0;k<l->count;k++)l->delta[k]=l->rhs[k]-psdot(l->u[k],a);
        psymmetric_solve(l->count,l->factor,l->delta);
        for(unsigned k=0;k<l->count;k++)a=psadd(a,l->s[k],l->delta[k]);
        l->acc=a;
    }
}
static void pred_bias(PLink* l,PBody* b,PhysicsVec gravity) {
    PhysicsVec omega=l->velocity.w;
    if(l->parent) {
        PhysicsVec wp=l->parent->velocity.w,wr=psub(omega,wp);
        double rates[6]={0};
        for(unsigned k=0;k<l->count;k++)rates[l->axis[k]]=l->speed[k];
        PhysicsVec relative=prot(l->frame,pred_vec(rates));
        PhysicsVec chart=pred_rotation(pred_vec(l->q+3),pred_vec(rates+3),true);
        l->c.w=padd(pcross(wp,wr),prot(l->frame,chart));
        PhysicsVec anchor=psub(l->r,l->tip);
        l->c.v=padd(pcross(wp,padd(pcross(wp,anchor),pmul(relative,2))),
            padd(pcross(l->c.w,l->tip),pcross(omega,pcross(omega,l->tip))));
    }
    PhysicsVec momentum=psmul(&l->inertia,(PSpatial){.w=omega}).w;
    l->bias.v=psub(pmul(psub(pmul(l->velocity.v,b->d.linear_damping),pmul(gravity,b->d.gravity_scale)),b->mass),b->force);
    l->bias.w=psub(padd(pcross(omega,momentum),pmul(momentum,b->d.angular_damping)),b->torque);
    l->force=l->bias;
}
static bool pred_prepare(PhysicsWorld* w,bool write,PhysicsError* e) {
    for(size_t n=0;n<w->d.body_count;n++) {
        size_t i=w->order[n];PLink* l=w->links+i;PBody* b=w->bodies+i;
        PhysicsVec translation=pcentre(b),rotation=pquat_log(b->d.pose.rotation);
        if(l->joint) {
            PJointGeometry g;
            if(!pjoint_geometry(w,l->joint,&g,e))return false;
            translation=prot(pqconj(g.a.rotation),g.delta);rotation=g.angular;
            if(l->joint->d.kind==PHYSICS_JOINT_HINGE)rotation.x=g.twist;
        }
        for(unsigned k=0;k<l->count;k++) {
            unsigned axis=l->axis[k];
            l->q[axis]=paxis(axis<3?translation:rotation,axis%3);l->speed[k]=0;
        }
        if(l->parent&&write)pred_pose(b,w->bodies+l->joint->a,l);
        pred_basis(w,i);pred_velocity(l,b,false);
        for(unsigned k=0;k<3;k++) {
            PhysicsVec axis=pbase(k);PhysicsQuat q=b->d.pose.rotation;
            l->inertia.column[k].v=pmul(axis,b->mass);
            l->inertia.column[k+3].w=prot(q,pmat(b->inertia,prot(pqconj(q),axis)));
        }
        l->articulated=l->composite=l->inertia;
        // Momentum projection preserves impulses applied at any link, including
        // initial velocities inconsistent with the tree's allowed motions.
        PSpatial actual={b->d.velocity,b->d.angular_velocity};
        l->force=psmul(&l->inertia,psadd(l->velocity,actual,-1));
    }
    if(!pred_factor(w,e))return false;
    pred_aba(w,false,NULL);
    for(size_t n=0;n<w->d.body_count;n++) {
        size_t i=w->order[n];PLink* l=w->links+i;PBody* b=w->bodies+i;
        memcpy(l->speed,l->delta,sizeof(l->speed));pred_velocity(l,b,write);pred_bias(l,b,w->d.gravity);
    }
    return true;
}
// RNEA propagates prescribed accelerations outward and net wrenches inward.
static void pred_rnea(PhysicsWorld* w,const double* desired,PhysicsCoordinate* out,bool bias) {
    for(size_t n=0;n<w->d.body_count;n++) {
        PLink* l=w->links+w->order[n];
        l->acc=l->c;
        if(l->parent)l->acc=psadd(l->acc,psdown(l->parent->acc,l->r),1);
        if(desired)for(unsigned k=0;k<l->count;k++)l->acc=psadd(l->acc,l->s[k],desired[l->offset+k]);
        l->force=psadd(l->bias,psmul(&l->inertia,l->acc),1);
    }
    for(size_t n=w->d.body_count;n-->0;) {
        PLink* l=w->links+w->order[n];
        for(unsigned k=0;k<l->count;k++) {
            double tau=psdot(l->s[k],l->force);PhysicsCoordinate* c=out+l->offset+k;
            if(bias)c->bias=tau;else c->inverse=tau;
        }
        if(l->parent)l->parent->force=psadd(l->parent->force,psup(l->force,l->r),1);
    }
}
// CRBA fills ancestor blocks from composite inertias. Disjoint branches
// have zero direct cross terms even though their accelerations can couple.
static void pred_crba(PhysicsWorld* w,double* matrix) {
    size_t d=w->dofs;memset(matrix,0,d*d*sizeof(double));
    for(size_t n=w->d.body_count;n-->0;) {
        PLink* l=w->links+w->order[n];
        for(unsigned k=0;k<l->count;k++) {
            size_t row=l->offset+k;PSpatial f=psmul(&l->composite,l->s[k]);
            for(PLink* p=l;p;p=p->parent) {
                for(unsigned j=0;j<p->count;j++) {
                    size_t col=p->offset+j;
                    matrix[row*d+col]=matrix[col*d+row]=psdot(p->s[j],f);
                }
                f=psup(f,p->r);
            }
        }
        if(l->parent)psaccumulate(&l->parent->composite,&l->composite,l->r);
    }
}
bool physics_dynamics(PhysicsWorld* w,size_t count,const double* effort,const double* desired,
        PhysicsCoordinate* out,double* matrix,PhysicsError* e) {
    if(!w||w->faulted||!w->d.reduced||!out||!matrix||count!=w->dofs||count>1024)
        return pfail(w,e,"invalid reduced dynamics output or matrix quota",0);
    for(size_t i=0;i<count;i++)if((effort&&!isfinite(effort[i]))||(desired&&!isfinite(desired[i])))
        return pfail(w,e,"nonfinite dynamics input",0);
    if(!pred_prepare(w,false,e))return false;
    pred_aba(w,true,effort);
    for(size_t i=0;i<w->d.body_count;i++) {
        PLink* l=w->links+i;
        for(unsigned k=0;k<l->count;k++) {
            unsigned axis=l->axis[k];
            out[l->offset+k]=(PhysicsCoordinate){.body=w->bodies[i].d.id,.joint=l->joint?l->joint->d.id:0,
                .axis=axis,.position=l->q[axis],.velocity=l->speed[k],.acceleration=l->delta[k]};
        }
    }
    pred_rnea(w,NULL,out,true);pred_rnea(w,desired,out,false);pred_crba(w,matrix);
    for(size_t i=0;i<count*count;i++)if(!isfinite(matrix[i]))return pfail(w,e,"nonfinite joint inertia",0);
    for(size_t i=0;i<count;i++)if(!isfinite(out[i].acceleration)||!isfinite(out[i].inverse)||!isfinite(out[i].bias))
        return pfail(w,e,"dynamics result outside numerical range",out[i].body);
    return true;
}
static double pred_response(PhysicsWorld* w,PBody* a,PBody* b,const PConstraintRow* row) {
    for(size_t i=0;i<w->d.body_count;i++)w->links[i].force=(PSpatial){0};
    PLink *x=w->links+(a-w->bodies),*y=w->links+(b-w->bodies);
    x->force=(PSpatial){row->linear,pmul(row->angular_a,-1)};
    y->force=(PSpatial){pmul(row->linear,-1),pmul(row->angular_b,-1)};
    pred_aba(w,false,NULL);
    return prow_rate(row,x->acc.v,x->acc.w,y->acc.v,y->acc.w);
}
static void pred_apply(PhysicsWorld* w,double scale) {
    for(size_t i=0;i<w->d.body_count;i++) {
        PLink* l=w->links+i;PBody* b=w->bodies+i;
        for(unsigned k=0;k<l->count;k++)l->speed[k]+=scale*l->delta[k];
        b->d.velocity=padd(b->d.velocity,pmul(l->acc.v,scale));
        b->d.angular_velocity=padd(b->d.angular_velocity,pmul(l->acc.w,scale));
    }
}
static void pred_row(PhysicsWorld* w,PBody* a,PBody* b,PConstraintRow* row) {
    double effective=pred_response(w,a,b,row);
    if(effective<=DBL_EPSILON)return;
    double gamma=row->gamma*(row->acceleration?effective:1),old=row->impulse;
    row->impulse=pclamp(old-(prow_speed(a,b,row)+row->bias+gamma*old)/(effective+gamma),row->lower,row->upper);
    pred_apply(w,row->impulse-old);
}
static void pred_constraints(PhysicsWorld* w) {
    for(size_t i=0;i<w->d.joint_count;i++) {
        PJoint* j=w->joints+i;
        for(unsigned k=0;k<j->row_count;k++) {
            PConstraintRow* row=j->rows+k;
            // Hard tree locks are already removed from the motion subspace.
            if(j->d.kind!=PHYSICS_JOINT_DISTANCE&&row->position&&row->lower==-DBL_MAX&&row->upper==DBL_MAX)continue;
            pred_row(w,w->bodies+j->a,w->bodies+j->b,row);
        }
    }
}
static bool pred_accelerate(PhysicsWorld* w,PhysicsError* e) {
    if(!pred_prepare(w,true,e))return false;
    pred_aba(w,true,NULL);pred_apply(w,w->d.timestep);
    for(size_t i=0;i<w->d.body_count;i++) {
        PBody* b=w->bodies+i;b->force=b->torque=pv(0,0,0);pwake(b);
        if(!pfinite(b->d.velocity)||!pfinite(b->d.angular_velocity))return pfail(w,e,"invalid reduced acceleration",b->d.id);
    }
    for(size_t i=0;i<w->d.joint_count;i++) {
        PJoint* j=w->joints+i;j->row_count=0;
        if(!pjoint_build_rows(w,j,e))return false;
    }
    return true;
}
// Recover the net wrench transmitted at each tree anchor, including
// eliminated directions. Contacts and non-tree rows are external loads.
static void pred_remove(PhysicsWorld* w,size_t a,size_t b,const PConstraintRow* row,double scale) {
    w->links[a].force=psadd(w->links[a].force,(PSpatial){pmul(row->linear,-1),row->angular_a},-scale);
    w->links[b].force=psadd(w->links[b].force,(PSpatial){row->linear,row->angular_b},-scale);
}
static bool pred_reactions(PhysicsWorld* w,PhysicsError* e) {
    double inv=1/w->d.timestep;
    for(size_t i=0;i<w->d.body_count;i++) {
        PLink* l=w->links+i;PBody* b=w->bodies+i;
        PSpatial v={b->d.velocity,b->d.angular_velocity};
        l->force=psadd(l->bias,psmul(&l->inertia,psadd(v,l->velocity,-1)),inv);
    }
    for(size_t i=0;i<w->contact_count;i++) {
        PContact* c=w->contacts+i;
        size_t a=w->colliders[c->a].body,b=w->colliders[c->b].body;
        PhysicsVec impulse=padd(pmul(c->normal,c->impulse),c->friction_impulse);
        PConstraintRow row=prow_linear(impulse,psub(c->point,pcentre(w->bodies+a)),psub(c->point,pcentre(w->bodies+b)));
        pred_remove(w,a,b,&row,inv);
    }
    for(size_t i=0;i<w->d.joint_count;i++) {
        PJoint* j=w->joints+i;
        if(j->d.kind==PHYSICS_JOINT_DISTANCE)for(unsigned k=0;k<j->row_count;k++)
            pred_remove(w,j->a,j->b,j->rows+k,inv*j->rows[k].impulse);
    }
    for(size_t n=w->d.body_count;n-->0;) {
        PLink* l=w->links+w->order[n];if(!l->parent)continue;
        PSpatial f=psup(l->force,l->tip);
        if(!pfinite(f.v)||!pfinite(f.w))return pfail(w,e,"invalid reduced joint reaction",l->joint->d.id);
        l->joint->force=f.v;l->joint->torque=f.w;
        l->parent->force=psadd(l->parent->force,psup(l->force,l->r),1);
    }
    return true;
}
static void pred_advance(PhysicsWorld* w,double dt) {
    for(size_t n=0;n<w->d.body_count;n++) {
        size_t i=w->order[n];PLink* l=w->links+i;PBody* b=w->bodies+i;
        if(!l->parent) {
            if(b->d.motion!=PHYSICS_FIXED)b->d.pose=ppose_integrate(b->d.pose,b->com,b->d.velocity,b->d.angular_velocity,dt);
        } else {
            for(unsigned k=0;k<l->count;k++)l->q[l->axis[k]]+=dt*l->speed[k];
            pred_pose(b,w->bodies+l->joint->a,l);
            pred_basis(w,i);
        }
        pred_velocity(l,b,true);
    }
}
