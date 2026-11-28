#include "cdi_launcher_diagnostics.h"
#include <stdio.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"diagnostics provider failed at %d: %s\n",__LINE__,#x);return 1;}}while(0)
int main(void) {
    CdiPlayerConfig config={0};config.diagnostics_recording=1;
    RecompLauncherCModProvider provider;cdi_launcher_diagnostics_init(&provider,&config);
    /* This is the complete feature-oriented UI boundary, not a package list. */
    CHECK(provider.feature_count && provider.feature_get && provider.feature_option_get &&
          provider.feature_choice_get && provider.feature_enable && provider.feature_set_option);
    CHECK(provider.ctx==&config && provider.feature_count(provider.ctx)==1);
    RecompLauncherCModFeature feature;CHECK(provider.feature_get(provider.ctx,0,&feature));
    CHECK(feature.enabled==1 && feature.option_count==0 && !strcmp(feature.name,"Gameplay Diagnostics"));
    RecompLauncherCModOption option;RecompLauncherCModChoice choice;
    CHECK(!provider.feature_option_get(provider.ctx,feature.package_id,feature.id,0,&option));
    CHECK(!provider.feature_choice_get(provider.ctx,feature.package_id,feature.id,"missing",0,&choice));
    CHECK(!provider.feature_set_option(provider.ctx,feature.package_id,feature.id,"missing","1"));
    CHECK(config.diagnostics_recording==1);
    CHECK(!provider.feature_enable(provider.ctx,"wrong",feature.id,0));
    CHECK(provider.feature_enable(provider.ctx,feature.package_id,feature.id,0));
    CHECK(provider.feature_get(provider.ctx,0,&feature) && !feature.enabled);
    CHECK(provider.commit(provider.ctx,"original-image"));
    CHECK(provider.feature_enable(provider.ctx,feature.package_id,feature.id,1));
    CHECK(provider.feature_get(provider.ctx,0,&feature) && feature.enabled);
    puts("complete zero-option diagnostics feature provider passed");return 0;
}
