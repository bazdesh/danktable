### changes
- horizontal scrollbar under the darkroom filmstrip, always on 
- default "darktable" style folder is no longer imported at every startup
- style list: interactive search off (code part of upstream PR #23160)
- **film inversion**: module originally from [dtrtusers fork](https://github.com/dtrtuser/darktable/tree/filminversion-clean), heavily modified - all internal settings have a slider, many features were added on top - midtone gamma, individual layer curves, subtractive saturation with skin protection, color timing per channel, channel crosstalk with some faux presets (frontier, some papers, etc.), 
- **glow**: module taken from [the same fork](https://github.com/dtrtuser/darktable/tree/filminversion-clean), modified with a "star" style with a rays count and a highlight colour setting 
- **film highlights**: new module, blown lights keep the colour of their surroundings; feathering, saturation and highlight compression, placed right after exposure
- **finalize**: new module made to serve as a way to get output sharpening on a downscaled image which then gets framed
- some things added to **spektrafilm** - see below


### spektrafilm
the module now has all the stuff that sits in pack.json adjustable in the gui ( = most of the sliders that are in the 0.3.3 version of spektrafilm reference - *lens blur, donor couplers, the full coupler matrix* - grain is measured in rms as in the 0.3.4 experimental version and has the *density/uniformity adjustable per rgb channel*); now it also comes with a few extra sliders - *luma grain and sparkle* (allows you to add some luminance variation to the grain), *clump variation and range* (instantly transforms the grain into something much more scanned film looking), *scanner grain* (one simple slider to add some extra pixel variance, placed after scan blur but before scan sharpening), also a *grain per EV* slider (grouped by 2EV) that allows you to add/reduce the grain amount based on the tone of the image.

<img width="346" height="470" alt="image" src="https://github.com/user-attachments/assets/291db4bc-95ff-4f6e-8438-d5de89a08951" /><img width="346" height="652" alt="image" src="https://github.com/user-attachments/assets/b622ba13-d081-46f4-a776-8921d820ab99" />



### film inversion 
the basic workflow is similar to the original module: it measures the frame automatically when you enable it or reset it, so on a real negative, with the module in its default place (before the input color profile), the result should look good out of the box, quite comparable to NegPy in my opinion.

if you use spektrafilm without print paper to make faux negatives, as I do, the module has to sit after spektrafilm. a measurement taken in its default place wont work there so after moving it either reset the module or draw the measure area over the picture to measure again. the measure area keeps your other settings, a reset puts every slider back to default and then recalculates the ones that it recalculates - only whats in the base tab - film base, maximum density, exposure anchor and the neutral correction. everything else is yours to play with (and theres a lot of it). the measure area picker only touches the base/density, the neutral point picker only touches the neutral correction - they wont undo changes you made in the other tabs.

<img width="1596" height="711" alt="image" src="https://github.com/user-attachments/assets/424a5659-fd56-46d0-8f5b-807db521912e" />

### film highlights

highlight reconstruction works per channel and assumes a neutral scene, so a light that clips in all three channels comes out white. this module takes the colour from the unclipped pixels around the light, gives it to the clipped pixels and keeps their luminance. when used with the highlight compression (scales the brightest channel down with a soft knee, using the same factor on all channels), a tone mapper (in my case spektrafilm) finally doesnt blow uniformly colored lights into white.

<img width="393" height="238" alt="image" src="https://github.com/user-attachments/assets/eed99bc8-4b86-4134-90cf-feacbcbb8b10" />



### finalize
resizes to a set long side (frame included), sharpens at that size (amount, radius, threshold, halo limit) and adds a white frame (constant border or square), placed after the output color profile - export with no size set (0×0). *full resolution preview* toggle for pixel-exact 100% zoom, slower because it processes the image as hqp would

<img width="348" height="274" alt="image" src="https://github.com/user-attachments/assets/79e4e013-9b28-441f-bd6f-07620c76756e" />

### install 

```sh
git clone --recurse-submodules https://github.com/bazdesh/danktable.git
cd danktable
./build.sh --prefix ~/opt/danktable --build-type Release --enable-ai --install
~/opt/danktable/bin/darktable
```

needs the usual darktable build dependencies, installing your distros `darktable` package once is an easy way to get those.
this repo is based on darktable master. it may upgrade your library database, but it should work fine if you were running the 5.7+ nightlies. it will not replace your existing darktable install, you just have to run in from the /opt/danktable/bin/ folder. edits made with the extra modules wont load in stock darktable. anyway, back up your `~/.config/darktable` first, you never know.

