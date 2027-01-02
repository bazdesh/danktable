#### feature changes
- horizontal scrollbar under the darkroom filmstrip, always on 
- default "darktable" style folder is no longer imported at every startup (export all your styles to a folder, reset the style module, import the exported styles, the darktable folder never comes back)
- style list: interactive search off (upstream PR #23160)
- **depth masks** in the masks panel - an ai model works out whats near and whats far, you pick the range with a slider. needs the model from [dt-depth-models](https://github.com/bazdesh/dt-depth-models)
- the "none" workflow now uses scene-ref masks
- **fuzz finder** in retouch - makes sensor dust easy to spot
- **RCD + IGV** demosaic method - detail from RCD, colors from IGV (taken from [RawTherapee](https://github.com/RawTherapee/RawTherapee)), a lot less moire. also less color noise at high iso. tiny colorful things can get paler, so not really an always on thing
- **spektrafilm**: major additions, see below
 
#### new modules
-  ~film inversion~ **film lab** - original idea/module from [dtrtusers fork](https://github.com/dtrtuser/darktable/tree/filminversion-clean), heavily modified - started with me wanting all the internal settings to have adjustable sliders, ended up adding many features on top, mainly inspired by negpy - print/paper contrast/densities, midtone gamma, individual layer curves, subtractive saturation with skin protection, color timing per channel, channel crosstalk with some faux presets (frontier, some paper stocks, etc.) that can leave skin alone; black and white support with split toning, supports positive (color or bnw) films too, which means that the module can be used as a full-fledged tone mapper (output is display-ref)
- **glow** - taken from [the same fork](https://github.com/dtrtuser/darktable/tree/filminversion-clean), modified with a "star" style with a rays count (sun stars galore) and a highlight colour setting (allows for faux anamorphic blue flares)
- **film highlights** - blown lights keep the colour of their surroundings; with feathering, saturation and highlight compression, allows you to pull blown highlights back and recolor them
- **upscale** - rudimentary upscaler, 1.5/2/3/4x - I use it before spektrafilm, but you do you
- **finalize** - a simple way to get wysiwyg output sharpening on a downscaled image, resolution calculated with a simple white frame thats included in the module
- **film gate** - adds a black frame with rough adjustable edges around your picture, with optional camera marks like on 120 film
- **film holder** - *gimmicky* - based on the film gate module, adds the edge of a scanning holder around the black frame (machined or filed out by hand) with the light that falls on it, plus sprocket holes, should be placed after the negative from spektrafilm, but before film lab
- **film damage** - *also gimmicky* - the tiny specks of dust you overlook when cleaning a scan, best seen zoomed in, and scratches on the black frame, goes between spektrafilm and film holder
- **bokeh** - emulates bokeh, very fun when used with the *depth mask*
- **moire removal** - evens out the false colors in fabric, tiles and so on, use it with a mask. if wide bands of color stay, raise the size

### spektrafilm additions

the module now has all the features that sit in pack.json adjustable in the gui ( = most of the sliders that are in the 0.3.3 version of spektrafilm reference: *lens blur, donor couplers, the full coupler matrix* - grain is measured in rms as in the 0.3.4 experimental version and has the *density/uniformity adjustable per rgb channel*)
now it also comes with new features/sliders - *luma grain and sparkle* (allows you to add some luminance variation to the grain), *clump variation and range* (instantly transforms the grain into something much more film looking), *scanner grain* (one simple slider to add some extra pixel variance, placed after scan blur but before scan sharpening), a *grain per EV* slider group (grouped by 2EV) that allows you to add/reduce the grain amount based on the tone of the image, finally a *mottle* slider that adds slight unevenness to the denser areas.
+ *camera colors* - the film sees the raw sensor colors instead of the input profile, great for led stage lights. uses measured data of 52 cameras ([rawtoaces-data](https://github.com/AcademySoftwareFoundation/rawtoaces-data)), needs color calibration off
+ *scan with* - scan the negative with a camera (white led, halogen, rgb led) or a lab/cinema scanner instead of the default daylight. only without print paper, measure again in film lab after changing it
+ *scene light* - shoot tungsten film in daylight, or daylight film under bulbs
+ *blue sky* - gives blues the spectrum of real skylight (CIE daylight data) instead of a blue surface. same color, but the film sees less red in it, so skies come out deeper. only for arctic and athanor, blue clothes change too
+ *foliage* - same thing for greens, with the spectrum of real leaves. they absorb more red than green paint of the same color, so they come out less yellow. only for arctic and athanor, green clothes change too

<img width="346" height="470" alt="image" src="https://github.com/user-attachments/assets/291db4bc-95ff-4f6e-8438-d5de89a08951" /><img width="346" height="652" alt="image" src="https://github.com/user-attachments/assets/b622ba13-d081-46f4-a776-8921d820ab99" />

### depth mask
+ *picker* next to the range slider - click on something and the mask takes its distance. in blurs and bokeh with *amount follows the mask* its a click to focus - what you click stays sharp, everything in front and behind gets blurred
+ *mask the input* checkbox in the masks panel - the mask limits what goes into the module instead of what comes out, so a glow or blur from the background can spill over whats in front of it (works great with the depth mask for haze)
+ *amount follows the mask* checkbox in the masks panel - makes it so that the mask dictates the amount for blurs, bokeh and glow modules, to make it much much more natural. in glow the far lights get a bigger glow and it stays behind whats near. (its one or the other; both options also work with other masks, not just the depth ones - good for blurs/bokeh/glow)
+ *extend short side blur* slider below the range, for blurs and bokeh with *amount follows the mask* - stretches the shorter of the two fades, so that a foreground close to the focus doesnt jump from sharp to fully blurred. 0% ends at its marker, 100% is as long as the other one
+ *falloff* slider below the range, for every module - the shape of the fades, to the right the mask gets strong sooner, to the left later
<img width="1276" height="1054" alt="image" src="https://github.com/user-attachments/assets/72239b5f-3da8-4fe2-a546-c9d0c622bade" />

### bokeh
comes with the usual settings, allows you to dial many lens looks, use with the depth mask (or any other mask) - the *amount follows the mask* is checked by default

<img width="447" height="666" alt="image" src="https://github.com/user-attachments/assets/3bbbb342-918f-4524-aa48-a70057a0026c" />

### film lab 

the basic workflow is similar to the original module: it measures the frame automatically when you enable it or reset it, so on a real negative, with the module in its default place (before the input color profile), the result should look good out of the box, quite comparable to NegPy in my opinion.

if you use spektrafilm without print paper to make faux negatives, as I do, the module has to sit after spektrafilm. a measurement taken in its default place wont work there so after moving it either reset the module or draw the measure area over the picture to measure again. the measure area keeps your other settings, a reset puts every slider back to default and then recalculates the ones that it recalculates - only whats in the base tab - film base, maximum density, exposure anchor and the neutral correction. everything else is yours to play with (and theres a lot of it). the measure area picker only touches the base/density, the neutral point picker only touches the neutral correction - they wont undo changes you made in the other tabs.

<img width="1596" height="711" alt="image" src="https://github.com/user-attachments/assets/424a5659-fd56-46d0-8f5b-807db521912e" />

### film highlights

highlight reconstruction works per channel and assumes a neutral scene, so a light that clips in all three channels comes out white. this module takes the colour from the unclipped pixels around the light, gives it to the clipped pixels and keeps their luminance. when used with the highlight compression (scales the brightest channel down with a soft knee, using the same factor on all channels), a tone mapper (in my case spektrafilm) finally doesnt blow uniformly colored lights into white.

<img width="393" height="238" alt="image" src="https://github.com/user-attachments/assets/eed99bc8-4b86-4134-90cf-feacbcbb8b10" />

### glow

streak/motion/halation/bloom stayls inspired by the new LrC update, with more sliders and options, the star style is inspired by the usual suspects - voigtlander lenses and gta vi

<img width="351" height="362" alt="image" src="https://github.com/user-attachments/assets/dc0076e0-70fd-47f9-8501-9bef3afee45e" />


### upscale

<img width="341" height="74" alt="image" src="https://github.com/user-attachments/assets/302b24f9-37e0-4ec1-a37c-13df6ff67e20" />

### film gate

goes before spektrafilm, so the frame is just film that got no light and the simulation does the rest. *fog* lifts the frame and the darkest blacks together. for 120 film theres a *notch* (one round or a double V) and *corner flare*. the frame turns with the camera, same in film holder, so one style works for both horizontal and vertical shots.

<img width="331" height="392" alt="image" src="https://github.com/user-attachments/assets/9b2df501-9559-40ba-888b-11547731c967" />

### film holder

four types to pick from: a *machined* one and three *filed out* ones (*crisp, rough, soft*), all made to look like real scans. picking a type also sets the sizes and light to start from. with film gate on, nothing in this module touches the picture itself, only whats around it.
+ *thickness* - the holder is a couple mm of material, so you see its wall, the upper edge is more out of focus than the lower one and each side catches the light a bit differently
+ *second edge* - real holders are two plates with the film in between, this adds the edge of the other one
+ *picture light* - the holder is lit through the film, so it picks up the colors of the picture next to it
+ *film tint* - gives the holder the color of the film, so it doesnt print yellow
+ *frame shadow* - makes the black frame lighter towards the holder
+ *skew*, *uneven sides* - for holders cut by hand, big angles need a wider frame in film gate
+ *imperfections* - uneven light and a fine texture on the holder, so it doesnt look like an overlay
+ *nicks* - where the file slipped, mostly near the corners
+ *edge lines* - thin lines next to the film, machined only
+ *sprocket holes* have their own tab - three real shapes, 8 per frame for 35mm, they also throw light on the holder. you can turn the holder off and keep only the holes

<img width="439" height="478" alt="image" src="https://github.com/user-attachments/assets/ccb8d216-941b-4b26-a9f1-734dc4ed581c" />

### film damage

the amounts and sizes are measured from real diy scans. all of it is generated, so it stays sharp at any size and every photo gets its own.
+ *density* - above 0 the dust blocks the light, which prints white from a negative and black on a slide, 50% is like in the scans, 100% is solid. below 0 its the opposite, spots where the emulsion is gone
+ every type of dust has its own slider, 50% is a pretty dirty scan
+ *color spots* - blue marks from pressure on the undeveloped film, only on the black frame
+ *on the black frame* - more or less dust there than on the photo, 3x is what a real scan had
+ *scratches* are only on the black frame, so they need film gate. *color* goes from white to blue ones, *long ones* adds longer and deeper ones
+ you can duplicate it and put the copy before spektrafilm - thats dust that sat on the film when you took the photo, prints dark and gets the grain over it

if film lab measures while theres a lot of dust, the colors can shift - turn the dust off, draw the measure area over the picture, turn the dust back on.

### finalize

resizes to a set long side (frame included), sharpens at that size (amount, radius, threshold, halo limit) and adds a white frame (constant border or square), placed after the output color profile - export with no size set (0×0). the *crop* section at the bottom cuts the framed result to a film format (with the ratio next to the name) and can level it. *full resolution preview* toggle for pixel-exact 100% zoom, slower because it processes the image as hqp would. this one should really only be used as a finalizer, it behaves buggy when you have it running and edit other modules (crop works, but tone eq with its interactive cursor is borked. doesnt bother me at this moment)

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

### example 1

base
<img width="2048" height="1381" alt="DSC_09402" src="https://github.com/user-attachments/assets/72bf67e8-407b-4fa4-aa49-6a022666ba44" />

film gate -> spektrafilm with portra 800 and no paper -> film holder -> film lab -> finalize
<img width="2048" height="1381" alt="DSC_0940" src="https://github.com/user-attachments/assets/f975d6e6-cc07-4dce-849b-e92f02527f38" />

### example 2

base
<img width="2048" height="1353" alt="DSC_06951" src="https://github.com/user-attachments/assets/ac195e2c-0984-464c-9477-8387c088582a" />

glow -> film gate -> spektrafilm with portra 800 and no paper -> film holder -> film lab -> finalize
<img width="2048" height="1381" alt="DSC_06952" src="https://github.com/user-attachments/assets/6e1c79a1-fa91-40ee-9344-3bda45b86e1d" />

glow -> *film highlighs* -> film gate -> spektrafilm with portra 800 and no paper -> film holder -> film lab -> finalize
<img width="2048" height="1381" alt="DSC_06953" src="https://github.com/user-attachments/assets/266e23c2-5b4c-4285-8a4f-709f7d455cfd" />

### example 3

spektrafilm with portra 800 and no paper -> film lab
<img width="2048" height="1353" alt="DSC_77153" src="https://github.com/user-attachments/assets/fdcc18cd-8447-4486-ab10-804ece9aa898" />

bokeh with a depth map mask (crazy anamorphic settings) -> spektrafilm with portra 800 and no paper -> film lab (the foreground looking bad here is fixed now)
<img width="2048" height="1353" alt="DSC_7715b" src="https://github.com/user-attachments/assets/bee80f60-0767-4820-bf3b-1c5e843acd9a" />

### example 4 (over the top)

clean image
<img width="1280" height="853" alt="DSC_25862" src="https://github.com/user-attachments/assets/e786e71f-f85f-40c3-a8e2-c19713bc4f3e" />

film highlights -> film gate -> spektrafilm with measured Zf data input, portra 400, no paper, RGB scan (one layer at a time) -> film damage -> film holder -> film lab 
<img width="1280" height="886" alt="DSC_2586" src="https://github.com/user-attachments/assets/317b4ef5-bbcf-4608-95be-a0550b1c6ecc" />

(some of the screenshots of the interface here are old versions, some of the text here is also claude speak)



